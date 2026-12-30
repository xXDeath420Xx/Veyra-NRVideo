// CertiFried build: veyra-headless.exe, Veyra's engine with no window and no Qt,
// controlled by the CertiFried Studio app over a local token HTTP API. Every
// presented frame goes to the app through the shared-texture output
// (SharedTextureOutput.h, session named on the command line).
//
//   veyra-headless.exe --session <16hex> --control-port <port|0> [--data-dir <dir>] [--parent-pid <pid>]
//                      [--runtime-root <Veyra version folder>]
//
// --runtime-root names the user's installed Veyra version folder; the NVIDIA (NGX),
// AMD (FidelityFX), Intel (XeSS) and other vendor runtimes are loaded from there, laid
// out as that folder lays them out (runtime::setRuntimeRoot). None is shipped with this
// exe. Without it, or when the folder has none of them, the status is error /
// runtime_missing ("Install Veyra to use this.") and starts are refused; nothing is
// downloaded.
//
// The token is one line on stdin. The ready line {"ready":true,"port":<p>} goes to
// stdout, which is then closed; logs go to <dataDir>\headless.log (never the token).
//
// The control API (routes, status fields, error codes, the exit deadline, the
// shared-output names) is specified in docs/HEADLESS.md; the request rules are in
// HeadlessControl.h. No request waits on a capture driver: start preparation and
// device listing run on background threads, one of each at a time.
// Settings changed here go to Veyra's own files (capture-preferences.v1,
// chain-session.v1, ui-session.v1), so the Veyra window sees them; a file this
// build could not read is never overwritten. The window's qml-preferences.v1.json
// and presets.v1 are only read.
//
// Test switches exist only in veyra-headless-test.exe (VEYRA_HEADLESS_TEST_SWITCHES,
// CMake option VEYRA_ENABLE_TEST_SWITCHES); veyra-headless.exe has no such code:
//   VEYRA_TEST_ALLOW_WARP=1            the engine may use the software adapter
//   VEYRA_TEST_HEADLESS_REPLAY=<file>  starts replay that file through the live
//                                      capture scheduler instead of a capture card
//   VEYRA_TEST_HEADLESS_STALL_MS=<ms>  each start preparation and device listing
//                                      first waits this long (a stuck driver)
#include "HeadlessControl.h"

#include "CapturePreferenceStore.h"
#include "veyra/Log.h"
#include "veyra/RuntimePaths.h"
#include "veyra/base/InstanceWindow.h"
#include "veyra/engine/EngineController.h"
#include "veyra/engine/PresetLibrary.h"
#include "veyra/engine/SharedFrameHeader.h"
#include "veyra/gfx/D3D12DeviceContext.h"
#include "veyra/source/CaptureCardSource.h"
#include "veyra/source/WasapiAudioInput.h"
#include "veyra/ui/PlayerUiFacade.h"

#include <io.h>
#include <shellapi.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <format>
#include <future>
#include <memory>
#include <mutex>
#include <variant>

using namespace veyra;
using headless::HttpRequest;
using headless::HttpResponse;
using headless::jsonQuote;
using headless::utf8;
using headless::wide;

namespace {
using Clock = std::chrono::steady_clock;
constexpr UINT kCommandMessage = WM_APP + 1;
constexpr UINT kQuitMessage = WM_APP + 2;
constexpr UINT_PTR kTickTimer = 1;
constexpr wchar_t kReplayDeviceId[] = L"test-replay";
constexpr wchar_t kReplayDeviceName[] = L"Test pattern (file replay)";
constexpr char kBusyText[] = "Veyra's window is open. Close it to use Veyra inside CertiFried Studio.";
constexpr char kInstallText[] = "Install Veyra to use this.";
constexpr auto kExitBudget = std::chrono::milliseconds(1800); // the app's limit is 2 s
constexpr uint64_t kDeviceCacheMs = 5000;

HttpResponse failure(int status, std::string_view code, std::string_view message) {
    return {status, "{\"ok\":false,\"error\":" + jsonQuote(code) + ",\"message\":" + jsonQuote(message) + "}"};
}
std::string stringMember(const headless::JsonValue& body, std::string_view key) {
    const auto* v = body.find(key);
    return v && v->string() ? *v->string() : std::string{};
}

#ifdef VEYRA_HEADLESS_TEST_SWITCHES
std::wstring environment(const wchar_t* name) {
    wchar_t value[4096]{};
    const DWORD n = GetEnvironmentVariableW(name, value, DWORD(std::size(value)));
    return n > 0 && n < std::size(value) ? std::wstring(value, n) : std::wstring{};
}
std::wstring testReplayFile() { return environment(L"VEYRA_TEST_HEADLESS_REPLAY"); }
void testStall() {
    const auto ms = environment(L"VEYRA_TEST_HEADLESS_STALL_MS");
    if (!ms.empty()) Sleep(DWORD(std::wcstoul(ms.c_str(), nullptr, 10)));
}
void applyTestAdapterSwitch() {
    if (!environment(L"VEYRA_TEST_ALLOW_WARP").empty()) gfx::setSoftwareAdapterAllowedForTests(true);
}
#else
std::wstring testReplayFile() { return {}; }
void testStall() {}
void applyTestAdapterSwitch() {}
#endif

// --- the 2 s exit -------------------------------------------------------------
// Armed once by /quit, the parent's exit or the end of the message loop. Shutdown
// works against this deadline; at the deadline the process ends whatever is
// still running (a driver call, a request thread).
// g_exitByMs is 0 until armed and is set in one atomic step by the first caller,
// so no reader ever sees an armed deadline without its time.
std::atomic<int64_t> g_exitByMs{0};
std::atomic<UINT> g_exitCode{0};
int64_t nowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count(); }
std::chrono::milliseconds exitTimeLeft(int64_t marginMs) {
    const int64_t by = g_exitByMs.load();
    if (!by) return kExitBudget - std::chrono::milliseconds(marginMs); // not armed: the whole budget
    return std::chrono::milliseconds(std::max<int64_t>(0, by - marginMs - nowMs()));
}
// `code`: the process exit code if the deadline ends it (0 for /quit and the
// parent's exit; the first caller's code wins).
void armExitDeadline(const char* why, UINT code) {
    int64_t unarmed = 0;
    const int64_t by = nowMs() + kExitBudget.count();
    if (!g_exitByMs.compare_exchange_strong(unarmed, by)) return;
    g_exitCode = code;
    log::info("headless", std::format("exiting: {} code={}", why, code));
    std::thread([] {
        Sleep(DWORD(exitTimeLeft(0).count()));
        log::warn("headless", "exit deadline reached; ending the process");
        Logger::instance().flush();
        TerminateProcess(GetCurrentProcess(), g_exitCode.load());
    }).detach();
}

// The Veyra window owns its profile through a named mutex (ProfileInstance). The
// check takes and releases it at once: the window can still start afterwards.
bool veyraWindowOpen(const std::filesystem::path& dataDir) {
    const auto key = instance::profileKey(dataDir);
    if (key.empty()) return false;
    const HANDLE mutex = CreateMutexW(nullptr, FALSE, key.c_str());
    if (!mutex) return false;
    const DWORD result = WaitForSingleObject(mutex, 0);
    const bool held = result == WAIT_TIMEOUT;
    if (result == WAIT_OBJECT_0 || result == WAIT_ABANDONED) ReleaseMutex(mutex);
    CloseHandle(mutex);
    return held;
}

// Same list as the window's capture dialog (DirectShow audio plus virtual speakers).
std::vector<source::CaptureDevice> captureAudioDevices() {
    auto devices = source::CaptureCardSource::deviceDetails(true);
    for (auto& endpoint : source::WasapiAudioInput::devices(true))
        devices.push_back({std::move(endpoint.name), std::move(endpoint.id), false, true, true});
    return devices;
}

struct ComScope {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComScope() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

// What a start resolved to: the engine path to open and what to remember.
struct StartPlan {
    std::wstring path, deviceId, label, formatKey;
    double fps = 0;
    bool replay = false;
    ui::CapturePreferences prefs;
};
// What the resolver needs from the main thread.
struct StartContext {
    std::wstring device;               // requested id or name; empty: the remembered one
    ui::CapturePreferences prefs;
    ui::PlayerUiFacade::CaptureSession last;
    std::wstring replayFile;
};

// The window's "continue last capture" rules: the remembered device, format,
// audio and colour, checked against what the machine reports now. Nothing else
// is picked for the user. Background thread: it talks to the capture driver.
std::variant<StartPlan, HttpResponse> resolveStart(const StartContext& c) {
    testStall();
    StartPlan plan;
    if (!c.replayFile.empty()) {
        if (!c.device.empty() && c.device != kReplayDeviceId && c.device != kReplayDeviceName)
            return failure(404, "device_not_found", "That capture device is not connected.");
        plan.path = c.replayFile;
        plan.deviceId = kReplayDeviceId;
        plan.label = kReplayDeviceName;
        plan.replay = true;
        return plan;
    }
    ComScope com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) return failure(500, "com_failed", "Windows could not list capture devices.");
    const auto video = source::CaptureCardSource::deviceDetails();
    std::wstring wanted = !c.device.empty() ? c.device : !c.prefs.videoPath.empty() ? c.prefs.videoPath : c.last.devicePath;
    if (wanted.empty()) return failure(409, "no_device", "Choose a capture device first.");
    size_t index = video.size();
    for (size_t k = 0; k < video.size(); ++k)
        if (video[k].path == wanted) index = k;
    if (index == video.size())
        for (size_t k = 0; k < video.size(); ++k)
            if (video[k].name == wanted) index = k;
    if (index == video.size()) return failure(404, "device_not_found", "That capture device is not connected.");
    const auto& device = video[index];
    const bool remembered = device.path == c.prefs.videoPath;
    std::wstring key = remembered ? c.prefs.formatKey : std::wstring{};
    if (key.empty() && device.path == c.last.devicePath) key = c.last.formatKey;
    if (key.empty())
        return failure(409, "format_needed", "Choose a capture format for this device in Veyra once, then try again.");
    source::CaptureFormatQueryInfo info;
    const auto formats = source::CaptureCardSource::formatsByPath(device.path, &info, key);
    const auto* format = source::selectCaptureFormat(formats, -1, key);
    if (!format) return failure(409, "format_unavailable", "The saved capture format is not offered by the device now. Choose it again in Veyra.");
    if (!format->supported) return failure(409, "format_unsupported", "Veyra cannot use the saved capture format. Choose another one in Veyra.");
    // Audio, as the window restores it.
    const auto audio = captureAudioDevices();
    // v2.2.5: embedded audio also covers the GC573 HDMI pin, and the saved 5.1/7.1
    // channel layout comes with the remembered device (QmlPlayerBridge_p.h restoreCaptureForm).
    int choice = source::kCaptureAudioDisabled;
    unsigned audioChannels = 0;
    if (remembered) {
        audioChannels = c.prefs.audioChannels;
        if (source::captureAudioIsEmbedded(c.prefs.audioMode)) {
            choice = c.prefs.audioMode;
        } else if (!c.prefs.audioPath.empty()) {
            bool found = false;
            for (size_t k = 0; k < audio.size() && !found; ++k)
                if (audio[k].path == c.prefs.audioPath && audio[k].audioMode() == c.prefs.audioMode) { choice = int(k); found = true; }
            if (!found) return failure(409, "audio_missing", "The saved audio input is not connected. Plug it in or choose another one in Veyra.");
        }
    } else {
        // A device used for the first time: the window's matcher for every capture card (setCaptureDeviceId).
        choice = source::CaptureCardSource::recommendCaptureAudio(device.path, video, audio).value_or(source::kCaptureAudioDisabled);
    }
    const auto* audioDevice = choice >= 0 && size_t(choice) < audio.size() ? &audio[size_t(choice)] : nullptr;
    const unsigned color = c.prefs.colorForDevice(device.path);
    const double fps = remembered ? c.prefs.requestedFps : 0;
    plan.path = source::CaptureCardSource::makeCapturePath(unsigned(index), device, format->index, choice, audioDevice, color, fps, format->key,
                                                           audioChannels);
    if (plan.path.empty()) return failure(500, "capture_path", "Veyra could not build the capture connection.");
    plan.deviceId = device.path;
    plan.label = device.name;
    plan.formatKey = format->key;
    plan.fps = fps > 0 ? fps : format->fps;
    // Remembered exactly as the window's persistCaptureSelection does.
    plan.prefs = c.prefs;
    plan.prefs.videoPath = device.path;
    plan.prefs.formatKey = format->key;
    plan.prefs.colorOverride = color;
    plan.prefs.requestedFps = fps;
    if (plan.prefs.deviceColors.size() < 128 || plan.prefs.deviceColors.contains(device.path)) plan.prefs.deviceColors[device.path] = color;
    plan.prefs.audioPath = audioDevice ? audioDevice->path : std::wstring{};
    plan.prefs.audioMode = audioDevice ? audioDevice->audioMode() : choice;
    plan.prefs.audioChannels = audioChannels;
    return plan;
}

// The /devices list. Shared with its refresh thread, which may outlive the host
// when a driver call does not return.
struct DeviceCache {
    std::mutex mutex;
    std::vector<std::pair<std::wstring, std::wstring>> devices; // id, name
    bool valid = false, refreshing = false;
    uint64_t refreshedAt = 0;
};
void refreshDevices(std::shared_ptr<DeviceCache> cache, std::wstring replayFile) {
    testStall();
    std::vector<std::pair<std::wstring, std::wstring>> devices;
    if (!replayFile.empty()) {
        devices.emplace_back(kReplayDeviceId, kReplayDeviceName);
    } else {
        ComScope com;
        for (auto& d : source::CaptureCardSource::videoDeviceNames()) devices.emplace_back(std::move(d.path), std::move(d.name));
    }
    std::lock_guard lock(cache->mutex);
    cache->devices = std::move(devices);
    cache->valid = true;
    cache->refreshing = false;
    cache->refreshedAt = GetTickCount64();
}

// Work for the main thread, posted to the hidden window.
struct Command {
    std::function<HttpResponse()> run;
    std::promise<HttpResponse> done;
};

class Host {
public:
    Host(HWND window, std::filesystem::path dataDir, std::wstring session)
        : window_(window), dataDir_(std::move(dataDir)), session_(std::move(session)), facade_(engine_, dataDir_),
          replayFile_(testReplayFile()) {}

    // Main thread, before the control server starts.
    bool initialize(std::string& error) {
        if (!replayFile_.empty()) log::warn("headless", "test build: file replay replaces capture devices");
        loadSettings();
        const bool runtimes = checkRuntimes();
        std::wstring sharedError;
        if (!engine_.setSharedOutput(true, session_, sharedError)) {
            error = utf8(sharedError);
            return false;
        }
        const auto qml = headless::readQmlPreferences(dataDir_ / L"qml-preferences.v1.json");
        log::info("headless", std::format("qml preferences readable={} autoResume={} lastSource={}", qml.readable, qml.autoResume, qml.lastSourceKind));
        publish();
        startDeviceRefresh();
        if (runtimes && qml.autoResume && qml.lastSourceKind == "capture") {
            log::info("headless", "automatically resuming the last capture session");
            requestStartInBackground({});
        }
        SetTimer(window_, kTickTimer, 100, nullptr);
        return true;
    }

    // Main thread: 10 times a second.
    void tick() {
        if (phase_ == Phase::Busy && pending_ && GetTickCount64() >= nextBusyCheck_) {
            nextBusyCheck_ = GetTickCount64() + 2000;
            if (!veyraWindowOpen(dataDir_)) {
                log::info("headless", "the Veyra window closed; starting the waiting capture");
                auto request = *pending_;
                pending_.reset();
                requestStartInBackground(request.device);
            }
        }
        const auto s = engine_.snapshot();
        if ((phase_ == Phase::Starting || phase_ == Phase::Running) && opened_ && s.sessionId == opened_) {
            if (s.failed) {
                fail("engine_failed", s.status.empty() ? std::string("the engine stopped") : utf8(s.status));
            } else if (s.running && s.frames > 0) {
                if (phase_ != Phase::Running) log::info("headless", std::format("running source={}x{}", s.sourceWidth, s.sourceHeight));
                phase_ = Phase::Running;
                errorCode_.clear();
            } else if (!s.running && engine_.idle()) {
                if (phase_ == Phase::Running) {
                    phase_ = Phase::Idle;
                    opened_ = 0;
                    errorCode_ = "capture_ended";
                    message_ = "The capture ended.";
                    log::info("headless", "session ended");
                } else {
                    fail("source_failed", s.status.empty() ? std::string("the source did not start") : utf8(s.status));
                }
            }
        } else if (phase_ == Phase::Stopping && engine_.idle()) {
            phase_ = Phase::Idle;
            log::info("headless", "stopped");
        }
        // Presented frames per second (generated ones included) once measured.
        fps_ = phase_ != Phase::Running ? 0.0 : s.submissionFps && *s.submissionFps > 0 ? *s.submissionFps : s.fps;
        publish();
    }

    // Request threads (several at once). Nothing here waits on a driver: settings
    // work runs on the main thread, driver work on background threads.
    HttpResponse handle(const HttpRequest& r) {
        if (r.method == "GET" && r.path == "/status") {
            std::lock_guard lock(cacheMutex_);
            return {200, statusJson_};
        }
        if (r.method == "GET" && r.path == "/devices") return devices();
        if (r.method == "GET" && r.path == "/presets") return onMain([this] { return presetList(); });
        std::optional<headless::JsonValue> body;
        if (r.method == "POST") {
            body = r.body.empty() ? headless::parseJson("{}") : headless::parseJson(r.body);
            if (!body || !body->isObject()) return failure(400, "invalid_json", "The request body must be a JSON object.");
        }
        if (r.method == "POST" && r.path == "/start") {
            const auto device = wide(stringMember(*body, "device"));
            const auto preset = wide(stringMember(*body, "preset"));
            return onMain([this, device, preset] { return startRequest(device, preset); });
        }
        if (r.method == "POST" && r.path == "/stop") return onMain([this] { return stop(); });
        if (r.method == "POST" && r.path == "/preset") {
            const auto name = wide(stringMember(*body, "name"));
            if (name.empty()) return failure(400, "name_required", "Name the preset to apply.");
            return onMain([this, name] { return applyPresetRequest(name); });
        }
        if (r.method == "POST" && r.path == "/quit") {
            armExitDeadline("/quit", 0);
            PostMessageW(window_, kQuitMessage, 0, 0);
            return {200, R"({"ok":true})"};
        }
        return failure(404, "not_found", "Unknown request.");
    }

    // Main thread: a queued command.
    void runCommand(LPARAM data) {
        std::unique_ptr<std::shared_ptr<Command>> holder(reinterpret_cast<std::shared_ptr<Command>*>(data));
        auto& command = **holder;
        command.done.set_value(quitting_ ? failure(503, "quitting", "Veyra is closing.") : command.run());
    }

    // Main thread: stops the engine against the exit deadline. True when the engine
    // is idle, so ordinary destruction is quick.
    bool shutdown() {
        quitting_ = true;
        KillTimer(window_, kTickTimer);
        engine_.stop();
        const auto deadline = Clock::now() + exitTimeLeft(500);
        while (!engine_.idle() && Clock::now() < deadline) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == kCommandMessage) runCommand(msg.lParam);
                else if (msg.message != WM_QUIT) DispatchMessageW(&msg);
            }
            Sleep(5);
        }
        const bool idle = engine_.idle();
        std::wstring ignored;
        engine_.setSharedOutput(false, {}, ignored); // producerAlive = 0, names closed
        log::info("headless", std::format("shutdown engineIdle={}", idle));
        return idle;
    }

private:
    enum class Phase { Idle, Starting, Running, Stopping, Busy, Failed };
    struct PendingStart {
        std::wstring device;
    };
    struct QueuedStart {
        std::wstring device;
        uint64_t generation = 0;
    };

    // Request thread: runs `run` on the main thread and waits for it. Main-thread
    // commands only touch files and the engine's queues, never a driver.
    HttpResponse onMain(std::function<HttpResponse()> run) {
        if (quitting_) return failure(503, "quitting", "Veyra is closing.");
        auto command = std::make_shared<Command>();
        command->run = std::move(run);
        auto done = command->done.get_future();
        if (!post(command)) return failure(503, "unavailable", "Veyra is not ready.");
        const auto deadline = Clock::now() + std::chrono::seconds(10);
        while (done.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
            if (quitting_ || Clock::now() > deadline) return failure(503, "busy", "Veyra did not answer in time.");
        }
        return done.get();
    }
    static bool post(HWND window, const std::shared_ptr<Command>& command) {
        auto* message = new std::shared_ptr<Command>(command);
        if (PostMessageW(window, kCommandMessage, 0, reinterpret_cast<LPARAM>(message))) return true;
        delete message;
        return false;
    }
    bool post(const std::shared_ptr<Command>& command) const { return post(window_, command); }

    // Main thread: reads the files the window writes. The chain session holds the
    // window's current effects; the default preset applies over it at start-up,
    // as in the window. While the window is open nothing is written.
    void loadSettings() {
        const bool windowOpen = veyraWindowOpen(dataDir_);
        // The window's own start-up migration of older preset stores; never while it runs.
        if (!windowOpen && !facade_.importLegacyStores()) log::warn("headless", "preset library not loaded: " + utf8(facade_.error()));
        loadUiSession();
        loadCapturePreferences();
        engine::EnhancementSettings base{};
        session_store_ = engine::ChainSession::initial(base);
        const bool exists = std::filesystem::exists(dataDir_ / L"chain-session.v1");
        auto restored = session_store_;
        sessionWritable_ = true;
        if (exists && !facade_.loadChainSession(restored)) {
            sessionWritable_ = false;
            log::warn("headless", "chain session not readable; defaults used and it is not saved: " + utf8(facade_.error()));
        } else {
            session_store_ = restored;
        }
        auto settings = base;
        const auto& configuration = session_store_.configurations[size_t(session_store_.active)];
        configuration.apply(settings);
        if (session_store_.originalHalfRate) settings.content = engine::ContentRate::Capture60To30Original;
        if (!applyEngineSettings(settings, configuration.chain)) {
            log::warn("headless", "saved effects not accepted; defaults used");
            session_store_ = engine::ChainSession::initial(base);
            applyEngineSettings(base, session_store_.configurations[0].chain);
        }
        currentPreset_.clear();
        const auto library = loadPresets();
        const auto& entries = library.entries();
        if (const auto def = library.defaultIndex(); def && *def < entries.size() && entries[*def].kind == engine::ChainMode::List) {
            const auto applied = applyPreset(entries[*def], !windowOpen);
            if (applied.status != 200) log::warn("headless", "default preset not applied: " + applied.body);
        }
        if (currentPreset_.empty()) currentPreset_ = matchingPreset(entries);
        log::info("headless", std::format("settings loaded presets={} preset={} device={} windowOpen={}", entries.size(), utf8(currentPreset_),
                                          capturePrefs_.videoPath.empty() ? "none" : "remembered", windowOpen));
    }

    // ui-session.v1: saved only when it was read (or is absent).
    void loadUiSession() {
        uiSessionWritable_ = facade_.loadPreferences();
        if (!uiSessionWritable_) log::warn("headless", "ui session not readable; it is not saved: " + utf8(facade_.error()));
    }
    // capture-preferences.v1: a file that cannot be read or parsed is never replaced.
    void loadCapturePreferences() {
        // A valid file may hold empty values; only a read or parse failure blocks saving.
        const auto loaded = ui::CapturePreferenceStore(dataDir_).tryLoad();
        capturePrefsWritable_ = loaded.has_value();
        capturePrefs_ = loaded.value_or(ui::CapturePreferences{});
        if (!capturePrefsWritable_) log::warn("headless", "capture preferences not readable; they are not saved");
    }

    bool applyEngineSettings(engine::EnhancementSettings settings, const engine::EffectChain& chain) {
        // The app shows an SDR source. Display-only: the saved effects keep the HDR choices.
        settings.forceSdrPreview = true;
        if (!settings.validate().empty()) return false;
        const auto order = engine::runtimeOrder(chain);
        if (!facade_.applySettings(settings, order)) return false;
        options_ = engine::PlayerOptions::from(facade_.pendingSettings(), order);
        return true;
    }

    // Read only: the window owns presets.v1 (and migrates older stores itself).
    engine::PresetLibrary loadPresets() const {
        engine::PresetLibrary library(dataDir_ / L"presets.v1");
        library.setIncludeBuiltins(false); // as the window: 2.0 ships no built-in presets
        if (!library.load()) log::warn("headless", "preset library not loaded: " + utf8(library.error()));
        return library;
    }

    std::wstring matchingPreset(const std::vector<engine::PresetEntry>& entries) const {
        const auto& active = session_store_.configurations[size_t(session_store_.active)].chain;
        const auto matches = [&](const engine::PresetEntry& e) {
            return e.kind == session_store_.active && engine::PresetLibrary::matchesChain(e.chain, active);
        };
        const auto& remembered = facade_.lastCaptureSession().presetName;
        for (const auto& e : entries)
            if (e.name == remembered && matches(e)) return e.name;
        for (const auto& e : entries)
            if (matches(e)) return e.name;
        return {};
    }

    HttpResponse presetList() const {
        const auto library = loadPresets();
        std::string out = "{\"presets\":[";
        bool first = true;
        for (const auto& e : library.entries()) {
            out += (first ? "" : ",") + jsonQuote(utf8(e.name));
            first = false;
        }
        return {200, out + "]}"};
    }

    // Main thread. List presets apply over the list configuration, as the window
    // applies them in list mode; the result is saved as the window's session.
    HttpResponse applyPreset(const engine::PresetEntry& entry, bool save) {
        if (entry.kind != engine::ChainMode::List)
            return failure(409, "node_preset", "This preset belongs to Veyra's node editor. Apply it in the Veyra window.");
        auto session = session_store_;
        if (!session.select(engine::ChainMode::List)) return failure(409, "session_invalid", "Veyra's saved effects are not valid.");
        auto& configuration = session.configurations[size_t(engine::ChainMode::List)];
        auto chain = configuration.chain;
        chain.mode = engine::ChainMode::List;
        auto settings = facade_.pendingSettings();
        configuration.apply(settings);
        const auto validation = engine::PresetLibrary::applyToChain(entry, chain, settings);
        if (!validation.accepted) return failure(409, "preset_rejected", validation.message);
        if (engine::moveLegacyExclusionToFrameGeneration(chain)) engine::fromChain(chain, settings);
        if (const auto error = settings.validate(); !error.empty()) return failure(409, "preset_invalid", error);
        if (!applyEngineSettings(settings, chain)) return failure(409, "preset_refused", "Veyra did not accept this preset.");
        configuration = engine::ChainConfiguration::capture(chain, facade_.pendingSettings(), configuration.selectedNr, configuration.selectedColour);
        session.originalHalfRate = settings.content == engine::ContentRate::Capture60To30Original;
        session_store_ = session;
        currentPreset_ = entry.name;
        bool saved = false;
        if (save && sessionWritable_) {
            saved = facade_.saveChainSession(session);
            if (!saved) log::warn("headless", "chain session not saved: " + utf8(facade_.error()));
        }
        log::info("headless", std::format("preset applied saved={}", saved));
        publish();
        return {200, std::format(R"({{"ok":true,"preset":{},"saved":{}}})", jsonQuote(utf8(entry.name)), saved)};
    }

    HttpResponse applyPresetRequest(const std::wstring& name) {
        if (veyraWindowOpen(dataDir_)) return failure(409, "device_busy", kBusyText);
        const auto library = loadPresets();
        for (const auto& e : library.entries())
            if (e.name == name) return applyPreset(e, true);
        return failure(404, "preset_not_found", "There is no preset with that name.");
    }

    // Request thread: the cached list; an old list is refreshed in the background.
    void startDeviceRefresh() {
        {
            std::lock_guard lock(devices_->mutex);
            if (devices_->refreshing) return;
            devices_->refreshing = true;
        }
        std::thread(refreshDevices, devices_, replayFile_).detach();
    }
    HttpResponse devices() {
        bool stale = false, refreshing = false;
        std::vector<std::pair<std::wstring, std::wstring>> list;
        {
            std::lock_guard lock(devices_->mutex);
            stale = !devices_->valid || GetTickCount64() - devices_->refreshedAt > kDeviceCacheMs;
            if (stale && !devices_->refreshing) {
                devices_->refreshing = true;
                std::thread(refreshDevices, devices_, replayFile_).detach();
            }
            refreshing = devices_->refreshing;
            list = devices_->devices;
        }
        std::wstring selected;
        {
            std::lock_guard lock(cacheMutex_);
            selected = selectedDevice_;
        }
        std::string out = "{\"devices\":[";
        bool first = true;
        for (const auto& [id, name] : list) {
            out += std::format(R"({}{{"id":{},"name":{},"selected":{}}})", first ? "" : ",", jsonQuote(utf8(id)), jsonQuote(utf8(name)), id == selected);
            first = false;
        }
        return {200, out + std::format(R"(],"stale":{},"refreshing":{}}})", stale, refreshing)};
    }

    // Main thread: /start. The busy check and the preset are immediate; the device
    // is prepared in the background and the answer is 202 with state "starting".
    HttpResponse startRequest(const std::wstring& device, const std::wstring& preset) {
        if (!checkRuntimes()) return refuseWithoutRuntimes();
        if (veyraWindowOpen(dataDir_)) return busy(device);
        reloadForStart();
        if (!preset.empty()) {
            const auto library = loadPresets();
            const engine::PresetEntry* found = nullptr;
            for (const auto& e : library.entries())
                if (e.name == preset) found = &e;
            if (!found) return failure(404, "preset_not_found", "There is no preset with that name.");
            if (auto applied = applyPreset(*found, true); applied.status != 200) return applied;
        }
        requestStartInBackground(device);
        return {phase_ == Phase::Busy ? 200 : 202, statusBody()};
    }

    // Main thread.
    HttpResponse busy(const std::wstring& device) {
        ++startGeneration_; // a start still being prepared must not open the device
        queuedStart_.reset();
        phase_ = Phase::Busy;
        errorCode_ = "device_busy";
        pending_ = PendingStart{device};
        nextBusyCheck_ = GetTickCount64() + 2000;
        message_ = kBusyText;
        log::info("headless", "the Veyra window holds the profile; capture waits");
        publish();
        return {200, statusBody()};
    }

    void reloadForStart() {
        loadCapturePreferences();
        loadUiSession();
    }

    StartContext contextFor(const std::wstring& device) const {
        return {device, capturePrefs_, facade_.lastCaptureSession(), replayFile_};
    }

    // Main thread: every start (a request, autoResume, the end of a busy wait).
    // The device is prepared on a background thread; only the newest start, not
    // stopped since, may open it.
    void requestStartInBackground(std::wstring device) {
        if (!checkRuntimes()) {
            refuseWithoutRuntimes();
            return;
        }
        if (veyraWindowOpen(dataDir_)) {
            busy(device);
            return;
        }
        const uint64_t generation = ++startGeneration_;
        opened_ = 0;
        phase_ = Phase::Starting;
        message_.clear();
        errorCode_.clear();
        pending_.reset();
        publish();
        if (resolverBusy_) {
            // One preparation at a time: this start waits for the one in flight (whose
            // result is now stale), then runs if nothing replaced or stopped it.
            queuedStart_ = QueuedStart{std::move(device), generation};
            log::info("headless", "start queued behind the one being prepared");
            return;
        }
        launchResolver(std::move(device), generation);
    }

    // Main thread: the single background preparation.
    void launchResolver(std::wstring device, uint64_t generation) {
        resolverBusy_ = true;
        const HWND window = window_;
        std::thread([this, window, generation, context = contextFor(device)] {
            auto resolved = resolveStart(context);
            auto command = std::make_shared<Command>();
            // Runs on the main thread, and only while the host exists (the queue is
            // pumped only by it).
            command->run = [this, generation, resolved = std::move(resolved)]() mutable { return finishStart(generation, std::move(resolved)); };
            post(window, command);
        }).detach();
    }

    // Main thread: after resolveStart.
    HttpResponse finishStart(uint64_t generation, std::variant<StartPlan, HttpResponse> resolved) {
        resolverBusy_ = false;
        if (queuedStart_) {
            auto queued = std::move(*queuedStart_);
            queuedStart_.reset();
            if (queued.generation == startGeneration_) launchResolver(std::move(queued.device), queued.generation);
        }
        if (generation != startGeneration_) {
            log::info("headless", "a start that was stopped or replaced is dropped");
            return failure(409, "superseded", "This start was stopped.");
        }
        if (auto* error = std::get_if<HttpResponse>(&resolved)) {
            const auto parsed = headless::parseJson(error->body);
            const auto code = parsed ? stringMember(*parsed, "error") : std::string{};
            fail(code.empty() ? "start_failed" : code, parsed ? stringMember(*parsed, "message") : std::string("the capture could not start"));
            publish();
            return *error;
        }
        auto& plan = std::get<StartPlan>(resolved);
        if (veyraWindowOpen(dataDir_)) return busy(plan.replay ? std::wstring{} : plan.deviceId);
        auto options = options_;
#ifdef VEYRA_HEADLESS_TEST_SWITCHES
        options.captureReplayForTest = plan.replay;
        if (plan.replay) options.softwareDecode = true;
#endif
        engine_.previewView({});
        engine_.open(window_, plan.path, options);
        opened_ = engine_.snapshot().sessionId;
        phase_ = Phase::Starting;
        device_ = plan.label;
        message_.clear();
        if (!plan.replay) {
            if (!capturePrefsWritable_) log::warn("headless", "capture settings not saved (file not readable)");
            else if (!ui::CapturePreferenceStore(dataDir_).save(plan.prefs)) log::warn("headless", "capture settings not saved");
            else capturePrefs_ = plan.prefs;
        }
        if (uiSessionWritable_) facade_.noteCaptureSession({plan.deviceId, plan.formatKey, currentPreset_, plan.fps, true});
        else log::warn("headless", "last capture session not saved (ui session not readable)");
        {
            std::lock_guard lock(cacheMutex_);
            selectedDevice_ = plan.deviceId;
        }
        log::info("headless", std::format("open session={} replay={}", opened_, plan.replay));
        publish();
        return {200, statusBody()};
    }

    // Main thread. Cancels any start being prepared or queued, and stops whatever
    // the engine runs, whatever the phase says: a restart keeps the old session
    // rendering until the new one opens.
    HttpResponse stop() {
        ++startGeneration_; // a start still being prepared is dropped when it finishes
        pending_.reset();
        queuedStart_.reset();
        if (!engine_.idle()) {
            engine_.stop();
            log::info("headless", "stop requested");
        }
        opened_ = 0;
        phase_ = engine_.idle() ? Phase::Idle : Phase::Stopping;
        message_.clear();
        errorCode_.clear();
        if (phase_ == Phase::Idle) checkRuntimes(); // a missing install stays reported
        publish();
        return {200, statusBody()};
    }

    // Main thread: the vendor runtimes of the Veyra install named by --runtime-root
    // (checked again at every start, so installing Veyra later is seen). None at all:
    // nothing can be enhanced, so the state is error / runtime_missing and starts are
    // refused. Only file presence is checked; nothing is loaded or downloaded here.
    bool checkRuntimes() {
        headless::VendorRuntimes found;
        if (!runtime::runtimeRoot().empty())
            found = headless::findVendorRuntimes(runtime::localRuntimeDirectory(), runtime::localDataDirectory());
        const auto missing = headless::missingRuntimeNames(found);
        if (!runtimesChecked_ || missing != runtimesMissing_)
            log::info("headless", std::format("vendor runtimes: root={} nvidia={} amd={} intel={}",
                                              runtime::runtimeRoot().empty() ? "none" : "given", found.nvidia, found.amd, found.intel));
        runtimesChecked_ = true;
        runtimesMissing_ = missing;
        if (found.any()) {
            if (phase_ == Phase::Failed && errorCode_ == "runtime_missing") {
                phase_ = Phase::Idle;
                errorCode_.clear();
                message_.clear();
            }
            return true;
        }
        ++startGeneration_; // nothing being prepared may open the device
        queuedStart_.reset();
        pending_.reset();
        fail("runtime_missing", kInstallText);
        return false;
    }
    HttpResponse refuseWithoutRuntimes() {
        publish();
        return failure(409, "runtime_missing", kInstallText);
    }

    void fail(std::string code, std::string message) {
        // A runtime family absent from the install is the likely reason an effect failed.
        if ((code == "engine_failed" || code == "source_failed") && !runtimesMissing_.empty())
            message += " (not in the Veyra install: " + runtimesMissing_ + " runtimes)";
        log::warn("headless", "failed: " + code + ": " + message);
        phase_ = Phase::Failed;
        errorCode_ = std::move(code);
        message_ = std::move(message);
        opened_ = 0;
    }

    static const char* stateName(Phase phase) {
        switch (phase) {
        case Phase::Idle: return "idle";
        case Phase::Starting: return "starting";
        case Phase::Running: return "running";
        case Phase::Stopping: return "stopping";
        case Phase::Busy: return "device_busy";
        case Phase::Failed: return "error";
        }
        return "idle";
    }

    // Main thread: the header status the app's source draws, and the cached /status.
    void publish() {
        uint32_t status = engine::kSharedFrameNoSignal;
        std::string text;
        switch (phase_) {
        case Phase::Running: status = engine::kSharedFrameOk; break;
        case Phase::Starting: text = "Veyra is starting the capture."; break;
        case Phase::Stopping:
        case Phase::Idle: text = message_.empty() ? "Veyra is stopped." : message_; break;
        case Phase::Busy: status = engine::kSharedFrameDeviceBusy; text = kBusyText; break;
        case Phase::Failed:
            status = engine::kSharedFrameError;
            text = errorCode_ == "runtime_missing" ? message_ : "Veyra could not start: " + message_;
            break;
        }
        if (status != headerStatus_ || text != headerText_) {
            engine_.setSharedOutputStatus(status, text);
            headerStatus_ = status;
            headerText_ = text;
        }
        const auto shared = engine_.sharedOutputSnapshot();
        statusText_ = phase_ == Phase::Running ? std::string("Veyra is running.") : text;
        width_ = shared.publishing ? shared.width : 0;
        height_ = shared.publishing ? shared.height : 0;
        std::lock_guard lock(cacheMutex_);
        statusJson_ = statusBody();
    }

    std::string statusBody() const {
        const double fps = std::isfinite(fps_) ? std::round(fps_ * 100) / 100 : 0.0;
        return std::format(R"({{"state":{},"device":{},"preset":{},"fps":{},"width":{},"height":{},"statusText":{},"errorCode":{}}})",
                           jsonQuote(stateName(phase_)), jsonQuote(utf8(device_)), jsonQuote(utf8(currentPreset_)), fps, width_, height_,
                           jsonQuote(statusText_), jsonQuote(errorCode_));
    }

    HWND window_;
    std::filesystem::path dataDir_;
    std::wstring session_;
    engine::EngineController engine_;
    ui::PlayerUiFacade facade_;
    std::wstring replayFile_;
    // Main thread only.
    engine::ChainSession session_store_;
    bool sessionWritable_ = true, uiSessionWritable_ = true, capturePrefsWritable_ = true;
    ui::CapturePreferences capturePrefs_;
    engine::PlayerOptions options_;
    Phase phase_ = Phase::Idle;
    std::optional<PendingStart> pending_;
    uint64_t nextBusyCheck_ = 0;
    uint64_t startGeneration_ = 0;
    bool resolverBusy_ = false;          // one start preparation in flight at most
    std::optional<QueuedStart> queuedStart_;
    std::string errorCode_;              // machine-readable reason for /status
    bool runtimesChecked_ = false;
    std::string runtimesMissing_;        // vendor runtime families not in the install ("NVIDIA, AMD")
    uint64_t opened_ = 0;
    std::wstring device_, currentPreset_;
    std::string message_, statusText_, headerText_;
    uint32_t headerStatus_ = 0xFFFFFFFFu;
    double fps_ = 0;
    uint32_t width_ = 0, height_ = 0;
    std::atomic<bool> quitting_{false};
    // Shared with the request threads.
    std::shared_ptr<DeviceCache> devices_ = std::make_shared<DeviceCache>();
    std::mutex cacheMutex_;
    std::string statusJson_ = R"({"state":"idle"})";
    std::wstring selectedDevice_;
};

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    auto* host = reinterpret_cast<Host*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (host) {
        if (message == kCommandMessage) { host->runCommand(l); return 0; }
        if (message == WM_TIMER && w == kTickTimer) { host->tick(); return 0; }
    }
    if (message == kQuitMessage || message == WM_CLOSE) { PostQuitMessage(0); return 0; }
    if (message == kCommandMessage) {
        // No host (start-up failure or shutdown): drop the command.
        delete reinterpret_cast<std::shared_ptr<Command>*>(l);
        return 0;
    }
    return DefWindowProcW(window, message, w, l);
}

// Ends a standard stream for good. When the CRT stream wraps the handle, freopen
// closes it through the CRT (no second close later); otherwise the handle is
// closed directly.
void closeStandard(DWORD which, FILE* stream, const char* mode) {
    const HANDLE handle = GetStdHandle(which);
    const int fd = _fileno(stream);
    if (fd >= 0 && handle && handle != INVALID_HANDLE_VALUE && _get_osfhandle(fd) == reinterpret_cast<intptr_t>(handle)) {
        FILE* reopened = nullptr;
        freopen_s(&reopened, "NUL", mode, stream);
        return;
    }
    if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    SetStdHandle(which, nullptr);
}

void writeReadyLine(const std::string& line) {
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        const auto text = line + "\n";
        WriteFile(out, text.data(), DWORD(text.size()), &written, nullptr);
        FlushFileBuffers(out);
    }
    closeStandard(STD_OUTPUT_HANDLE, stdout, "w"); // stdout closes after the ready line
}

// Follows the app: when its process ends, Veyra stops and the process ends within 2 s.
void watchParent(HANDLE parent, HWND window) {
    std::thread([parent, window] {
        WaitForSingleObject(parent, INFINITE);
        CloseHandle(parent);
        armExitDeadline("parent process ended", 0);
        PostMessageW(window, kQuitMessage, 0, 0);
    }).detach();
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    std::vector<std::wstring> args;
    int count = 0;
    if (auto* argv = CommandLineToArgvW(GetCommandLineW(), &count)) {
        for (int i = 1; i < count; ++i) args.emplace_back(argv[i]);
        LocalFree(argv);
    }
    headless::Arguments arguments;
    std::string error;
    if (!headless::parseArguments(args, arguments, error)) {
        writeReadyLine(R"({"ready":false,"error":)" + jsonQuote(error) + "}");
        return 2;
    }
    // The parent's handle first: its process id cannot be reused while it is open.
    HANDLE parent = nullptr;
    if (arguments.parentPid) {
        parent = OpenProcess(SYNCHRONIZE, FALSE, arguments.parentPid);
        if (!parent) {
            writeReadyLine(R"({"ready":false,"error":"parent process not found"})");
            return 2;
        }
    }
    // The token never appears on the command line, in a log or in a response.
    auto token = headless::readTokenLine(GetStdHandle(STD_INPUT_HANDLE));
    closeStandard(STD_INPUT_HANDLE, stdin, "r");
    if (!token) {
        writeReadyLine(R"({"ready":false,"error":"no valid token on stdin"})");
        return 2;
    }
    applyTestAdapterSwitch();
    // Before anything resolves a runtime path. A folder that is not there is not used
    // (the status then says to install Veyra; nothing is created in it).
    std::error_code rootError;
    const bool runtimeRootUsable = !arguments.runtimeRoot.empty() && std::filesystem::is_directory(arguments.runtimeRoot, rootError);
    if (runtimeRootUsable) runtime::setRuntimeRoot(arguments.runtimeRoot);
    const auto dataDir = arguments.dataDir.empty() ? runtime::userDataDirectory() / L"user-data-2.0.0" : arguments.dataDir;
    std::error_code ec;
    std::filesystem::create_directories(dataDir, ec);
    Logger::instance().setConsoleEnabled(false);
    Logger::instance().startAsync();
    Logger::instance().setRotation(16ull << 20, 64ull << 20);
    Logger::instance().openFile((dataDir / L"headless.log").wstring(), true);
    log::info("headless", std::format("start pid={} session={} requestedPort={} parent={} runtimeRoot={}", GetCurrentProcessId(),
                                      utf8(arguments.session), arguments.controlPort, arguments.parentPid,
                                      arguments.runtimeRoot.empty() ? std::string("none") : runtimeRootUsable ? utf8(arguments.runtimeRoot.wstring())
                                                                                                    : "not a folder: " + utf8(arguments.runtimeRoot.wstring())));

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = windowProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"VeyraHeadlessVideo";
    RegisterClassExW(&wc);
    // Hidden, never shown: the presenter needs a live window with a real size.
    const HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"Veyra (headless)", WS_POPUP, 0, 0, 1280,
                                        720, nullptr, nullptr, instance, nullptr);
    if (!window) {
        log::error("headless", std::format("window creation failed error={}", GetLastError()));
        writeReadyLine(R"({"ready":false,"error":"window creation failed"})");
        Logger::instance().closeFile();
        return 3;
    }
    if (parent) watchParent(parent, window);
    int exitCode = 0;
    {
        auto host = std::make_unique<Host>(window, dataDir, arguments.session);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(host.get()));
        headless::ControlServer server;
        if (!host->initialize(error)) {
            log::error("headless", "shared output failed: " + error);
            writeReadyLine(R"({"ready":false,"error":)" + jsonQuote(error) + "}");
            exitCode = 3;
        } else if (!server.start(arguments.controlPort, std::move(*token), [&host](const HttpRequest& r) { return host->handle(r); }, error)) {
            log::error("headless", "control server failed: " + error);
            writeReadyLine(R"({"ready":false,"error":)" + jsonQuote(error) + "}");
            exitCode = 3;
        } else {
            log::info("headless", std::format("control listening on 127.0.0.1:{}", server.port()));
            writeReadyLine(std::format(R"({{"ready":true,"port":{}}})", server.port()));
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (token) SecureZeroMemory(token->data(), token->size());
        // One deadline for everything below (the parent or /quit may have armed it already).
        armExitDeadline("shutdown", UINT(exitCode));
        const bool idle = host->shutdown();
        const bool serverStopped = server.stop(exitTimeLeft(150));
        log::info("headless", std::format("exit code={} engineIdle={} serverStopped={}", exitCode, idle, serverStopped));
        Logger::instance().flush();
        if (!idle || !serverStopped) {
            // A driver call or a request thread is still running: end now rather than
            // wait on it (the app expects the exit within 2 s).
            TerminateProcess(GetCurrentProcess(), g_exitCode.load());
        }
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
    }
    DestroyWindow(window);
    Logger::instance().closeFile();
    return exitCode;
}
