// CertiFried build: veyra-headless.exe, Veyra's engine with no window and no Qt,
// controlled by the CertiFried Studio app over a local token HTTP API. Every
// presented frame goes to the app through the shared-texture output
// (SharedTextureOutput.h, session named on the command line).
//
//   veyra-headless.exe --session <16hex> --control-port <port|0> [--data-dir <dir>] [--parent-pid <pid>]
//
// The token is one line on stdin. The ready line {"ready":true,"port":<p>} goes to
// stdout, which is then closed; logs go to <dataDir>\headless.log (never the token).
//
// Routes (HeadlessControl.h has the request rules):
//   GET  /status   {state, device, preset, fps, width, height, statusText}
//   GET  /devices  {"devices":[{"id","name","selected"}]}
//   GET  /presets  {"presets":[names]}
//   POST /start    {"device"?: id or name, "preset"?: name}
//   POST /stop
//   POST /preset   {"name": name}
//   POST /quit
// Settings changed here go to Veyra's own files (capture-preferences.v1,
// chain-session.v1, ui-session.v1), so the Veyra window sees them. The window's
// qml-preferences.v1.json is only read (lastSource, autoResume).
//
// Test hooks (CI on WARP; never set by the app):
//   VEYRA_TEST_HEADLESS_REPLAY=<file>  /start replays that file through the live
//                                      capture scheduler instead of a capture card
//   VEYRA_TEST_ALLOW_WARP=1            the engine may use the software adapter
#include "HeadlessControl.h"

#include "CapturePreferenceStore.h"
#include "veyra/Log.h"
#include "veyra/RuntimePaths.h"
#include "veyra/base/InstanceWindow.h"
#include "veyra/engine/EngineController.h"
#include "veyra/engine/PresetLibrary.h"
#include "veyra/engine/SharedFrameHeader.h"
#include "veyra/source/CaptureCardSource.h"
#include "veyra/source/WasapiAudioInput.h"
#include "veyra/ui/PlayerUiFacade.h"

#include <shellapi.h>

#include <chrono>
#include <cmath>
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
constexpr UINT kCommandMessage = WM_APP + 1;
constexpr UINT kQuitMessage = WM_APP + 2;
constexpr UINT_PTR kTickTimer = 1;
constexpr wchar_t kReplayDeviceId[] = L"test-replay";
constexpr wchar_t kReplayDeviceName[] = L"Test pattern (file replay)";
constexpr char kBusyText[] = "Veyra's window is open. Close it to use Veyra inside CertiFried Studio.";
constexpr auto kShutdownBudget = std::chrono::milliseconds(1500); // the app's limit is 2 s

HttpResponse failure(int status, std::string_view code, std::string_view message) {
    return {status, "{\"ok\":false,\"error\":" + jsonQuote(code) + ",\"message\":" + jsonQuote(message) + "}"};
}
std::string stringMember(const headless::JsonValue& body, std::string_view key) {
    const auto* v = body.find(key);
    return v && v->string() ? *v->string() : std::string{};
}

std::wstring environment(const wchar_t* name) {
    wchar_t value[4096]{};
    const DWORD n = GetEnvironmentVariableW(name, value, DWORD(std::size(value)));
    return n > 0 && n < std::size(value) ? std::wstring(value, n) : std::wstring{};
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

// What /start resolved to: the engine path to open and what to remember.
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
// is picked for the user. Any thread; it talks to the capture driver.
std::variant<StartPlan, HttpResponse> resolveStart(const StartContext& c) {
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
    int choice = source::kCaptureAudioDisabled;
    if (remembered) {
        if (c.prefs.audioMode == source::kCaptureAudioFromVideoDevice) {
            choice = source::kCaptureAudioFromVideoDevice;
        } else if (!c.prefs.audioPath.empty()) {
            bool found = false;
            for (size_t k = 0; k < audio.size() && !found; ++k)
                if (audio[k].path == c.prefs.audioPath && audio[k].audioMode() == c.prefs.audioMode) { choice = int(k); found = true; }
            if (!found) return failure(409, "audio_missing", "The saved audio input is not connected. Plug it in or choose another one in Veyra.");
        }
    } else {
        choice = source::CaptureCardSource::recommendElgatoCaptureAudio(device.path, video, audio).value_or(source::kCaptureAudioDisabled);
    }
    const auto* audioDevice = choice >= 0 && size_t(choice) < audio.size() ? &audio[size_t(choice)] : nullptr;
    const unsigned color = c.prefs.colorForDevice(device.path);
    const double fps = remembered ? c.prefs.requestedFps : 0;
    plan.path = source::CaptureCardSource::makeCapturePath(unsigned(index), device, format->index, choice, audioDevice, color, fps, format->key);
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
    return plan;
}

class Host {
public:
    Host(HWND window, std::filesystem::path dataDir, std::wstring session)
        : window_(window), dataDir_(std::move(dataDir)), session_(std::move(session)), facade_(engine_, dataDir_),
          replayFile_(environment(L"VEYRA_TEST_HEADLESS_REPLAY")) {}

    // Main thread, before the control server starts.
    bool initialize(std::string& error) {
        if (!replayFile_.empty()) log::warn("headless", "test file replay replaces capture devices (VEYRA_TEST_HEADLESS_REPLAY)");
        loadSettings();
        std::wstring sharedError;
        if (!engine_.setSharedOutput(true, session_, sharedError)) {
            error = utf8(sharedError);
            return false;
        }
        const auto qml = headless::readQmlPreferences(dataDir_ / L"qml-preferences.v1.json");
        log::info("headless", std::format("qml preferences readable={} autoResume={} lastSource={}", qml.readable, qml.autoResume, qml.lastSourceKind));
        publish();
        if (qml.autoResume && qml.lastSourceKind == "capture") {
            log::info("headless", "automatically resuming the last capture session");
            requestStartInBackground({});
        }
        SetTimer(window_, kTickTimer, 100, nullptr);
        return true;
    }

    // Main thread: 10 times a second.
    void tick() {
        if (phase_ == Phase::Busy && pending_ && !resolving_ && GetTickCount64() >= nextBusyCheck_) {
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
                fail(s.status.empty() ? std::string("the engine stopped") : utf8(s.status));
            } else if (s.running && s.frames > 0) {
                if (phase_ != Phase::Running) log::info("headless", std::format("running source={}x{}", s.sourceWidth, s.sourceHeight));
                phase_ = Phase::Running;
            } else if (!s.running && engine_.idle()) {
                if (phase_ == Phase::Running) {
                    phase_ = Phase::Idle;
                    opened_ = 0;
                    message_ = "The capture ended.";
                    log::info("headless", "session ended");
                } else {
                    fail(s.status.empty() ? std::string("the source did not start") : utf8(s.status));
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

    // Control thread: every request. Engine and settings work runs on the main thread.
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
        if (r.method == "POST" && r.path == "/start") return start(wide(stringMember(*body, "device")), wide(stringMember(*body, "preset")));
        if (r.method == "POST" && r.path == "/stop") return onMain([this] { return stop(); });
        if (r.method == "POST" && r.path == "/preset") {
            const auto name = wide(stringMember(*body, "name"));
            if (name.empty()) return failure(400, "name_required", "Name the preset to apply.");
            return onMain([this, name] { return applyPresetRequest(name); });
        }
        if (r.method == "POST" && r.path == "/quit") {
            PostMessageW(window_, kQuitMessage, 0, 0);
            return {200, R"({"ok":true})"};
        }
        return failure(404, "not_found", "Unknown request.");
    }

    // Main thread: a queued command from handle().
    void runCommand(LPARAM data) {
        std::unique_ptr<std::shared_ptr<Command>> holder(reinterpret_cast<std::shared_ptr<Command>*>(data));
        auto& command = **holder;
        command.done.set_value(quitting_ ? failure(503, "quitting", "Veyra is closing.") : command.run());
    }

    // Main thread: stops within kShutdownBudget. True when the engine is idle, so
    // ordinary destruction is quick.
    bool shutdown() {
        quitting_ = true;
        KillTimer(window_, kTickTimer);
        engine_.stop();
        const auto deadline = std::chrono::steady_clock::now() + kShutdownBudget;
        while (!engine_.idle() && std::chrono::steady_clock::now() < deadline) {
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

    bool quitting() const { return quitting_; }

private:
    enum class Phase { Idle, Starting, Running, Stopping, Busy, Failed };
    struct Command {
        std::function<HttpResponse()> run;
        std::promise<HttpResponse> done;
    };
    struct PendingStart {
        std::wstring device;
    };

    HttpResponse onMain(std::function<HttpResponse()> run) {
        if (quitting_) return failure(503, "quitting", "Veyra is closing.");
        auto command = std::make_shared<Command>();
        command->run = std::move(run);
        auto done = command->done.get_future();
        auto* message = new std::shared_ptr<Command>(command);
        if (!PostMessageW(window_, kCommandMessage, 0, reinterpret_cast<LPARAM>(message))) {
            delete message;
            return failure(503, "unavailable", "Veyra is not ready.");
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (done.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
            if (quitting_ || std::chrono::steady_clock::now() > deadline) return failure(503, "busy", "Veyra did not answer in time.");
        }
        return done.get();
    }

    // Main thread: reads the files the window writes. The chain session holds the
    // window's current effects; the default preset applies over it at start-up,
    // as in the window.
    void loadSettings() {
        if (!facade_.importLegacyStores()) log::warn("headless", "preset library not loaded: " + utf8(facade_.error()));
        if (!facade_.loadPreferences()) log::warn("headless", "ui session not loaded: " + utf8(facade_.error()));
        capturePrefs_ = ui::CapturePreferenceStore(dataDir_).load();
        engine::EnhancementSettings base{};
        session_store_ = engine::ChainSession::initial(base);
        const bool exists = std::filesystem::exists(dataDir_ / L"chain-session.v1");
        auto restored = session_store_;
        sessionWritable_ = true;
        if (exists && !facade_.loadChainSession(restored)) {
            // Never overwrite a session the window wrote but this build cannot read.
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
            const auto applied = applyPreset(entries[*def]);
            if (applied.status != 200) log::warn("headless", "default preset not applied: " + applied.body);
        }
        if (currentPreset_.empty()) currentPreset_ = matchingPreset(entries);
        log::info("headless", std::format("settings loaded presets={} preset={} device={}", entries.size(), utf8(currentPreset_),
                                          capturePrefs_.videoPath.empty() ? "none" : "remembered"));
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

    engine::PresetLibrary loadPresets() {
        ui::PlayerUiFacade fresh(engine_, dataDir_); // picks up the window's edits
        if (!fresh.importLegacyStores()) log::warn("headless", "preset library not loaded: " + utf8(fresh.error()));
        return fresh.presets();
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

    HttpResponse presetList() {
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
    HttpResponse applyPreset(const engine::PresetEntry& entry) {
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
        if (sessionWritable_) {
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
            if (e.name == name) return applyPreset(e);
        return failure(404, "preset_not_found", "There is no preset with that name.");
    }

    // Control thread.
    HttpResponse devices() {
        std::wstring selected;
        {
            std::lock_guard lock(cacheMutex_);
            selected = selectedDevice_;
        }
        std::string out = "{\"devices\":[";
        if (!replayFile_.empty()) {
            out += std::format(R"({{"id":{},"name":{},"selected":true}})", jsonQuote(utf8(kReplayDeviceId)), jsonQuote(utf8(kReplayDeviceName)));
        } else {
            ComScope com;
            bool first = true;
            for (const auto& d : source::CaptureCardSource::deviceDetails()) {
                out += std::format(R"({}{{"id":{},"name":{},"selected":{}}})", first ? "" : ",", jsonQuote(utf8(d.path)), jsonQuote(utf8(d.name)),
                                   d.path == selected);
                first = false;
            }
        }
        return {200, out + "]}"};
    }

    // Control thread: /start. The busy check and the settings snapshot run on the
    // main thread, the driver queries here, the open on the main thread again.
    HttpResponse start(const std::wstring& device, const std::wstring& preset) {
        // Shared, not borrowed: onMain can give up waiting while the command still runs.
        auto context = std::make_shared<StartContext>();
        auto admitted = onMain([this, context, device, preset] {
            if (resolving_) return failure(409, "starting", "Veyra is already starting a capture.");
            reloadForStart();
            if (!preset.empty()) {
                const auto library = loadPresets();
                const engine::PresetEntry* found = nullptr;
                for (const auto& e : library.entries())
                    if (e.name == preset) found = &e;
                if (!found) return failure(404, "preset_not_found", "There is no preset with that name.");
                if (veyraWindowOpen(dataDir_)) return busy(device);
                if (auto applied = applyPreset(*found); applied.status != 200) return applied;
            }
            if (veyraWindowOpen(dataDir_)) return busy(device);
            *context = contextFor(device);
            resolving_ = true;
            opened_ = 0; // until finishStart opens the new session
            phase_ = Phase::Starting;
            message_.clear();
            publish();
            return HttpResponse{202, {}};
        });
        if (admitted.status != 202) return admitted;
        auto resolved = resolveStart(*context);
        return onMain([this, resolved = std::move(resolved)]() mutable { return finishStart(std::move(resolved)); });
    }

    // Main thread.
    HttpResponse busy(const std::wstring& device) {
        phase_ = Phase::Busy;
        pending_ = PendingStart{device};
        nextBusyCheck_ = GetTickCount64() + 2000;
        message_ = kBusyText;
        log::info("headless", "the Veyra window holds the profile; capture waits");
        publish();
        return {200, statusBody()};
    }

    void reloadForStart() {
        capturePrefs_ = ui::CapturePreferenceStore(dataDir_).load();
        facade_.loadPreferences();
    }

    StartContext contextFor(const std::wstring& device) const {
        return {device, capturePrefs_, facade_.lastCaptureSession(), replayFile_};
    }

    // Main thread: after resolveStart on another thread.
    HttpResponse finishStart(std::variant<StartPlan, HttpResponse> resolved) {
        resolving_ = false;
        if (auto* error = std::get_if<HttpResponse>(&resolved)) {
            const auto parsed = headless::parseJson(error->body);
            fail(parsed ? stringMember(*parsed, "message") : std::string("the capture could not start"));
            publish();
            return *error;
        }
        auto& plan = std::get<StartPlan>(resolved);
        if (veyraWindowOpen(dataDir_)) return busy(plan.replay ? std::wstring{} : plan.deviceId);
        auto options = options_;
        options.captureReplayForTest = plan.replay;
        if (plan.replay) options.softwareDecode = true;
        engine_.previewView({});
        engine_.open(window_, plan.path, options);
        opened_ = engine_.snapshot().sessionId;
        phase_ = Phase::Starting;
        device_ = plan.label;
        message_.clear();
        pending_.reset();
        if (!plan.replay) {
            if (!ui::CapturePreferenceStore(dataDir_).save(plan.prefs)) log::warn("headless", "capture settings not saved");
            else capturePrefs_ = plan.prefs;
            facade_.noteCaptureSession({plan.deviceId, plan.formatKey, currentPreset_, plan.fps, true});
        }
        {
            std::lock_guard lock(cacheMutex_);
            selectedDevice_ = plan.deviceId;
        }
        log::info("headless", std::format("open session={} replay={}", opened_, plan.replay));
        publish();
        return {200, statusBody()};
    }

    // Main thread: autoResume and the wait for the Veyra window to close.
    void requestStartInBackground(std::wstring device) {
        if (resolving_) return;
        if (veyraWindowOpen(dataDir_)) {
            busy(device);
            return;
        }
        resolving_ = true;
        opened_ = 0;
        phase_ = Phase::Starting;
        message_.clear();
        publish();
        const HWND window = window_;
        auto context = contextFor(device);
        std::thread([window, context = std::move(context), this] {
            auto resolved = resolveStart(context);
            auto command = std::make_shared<Command>();
            command->run = [this, resolved = std::move(resolved)]() mutable { return finishStart(std::move(resolved)); };
            auto* message = new std::shared_ptr<Command>(command);
            if (!PostMessageW(window, kCommandMessage, 0, reinterpret_cast<LPARAM>(message))) delete message;
        }).detach();
    }

    HttpResponse stop() {
        pending_.reset();
        if (phase_ == Phase::Busy || phase_ == Phase::Failed || phase_ == Phase::Idle) {
            phase_ = Phase::Idle;
            message_.clear();
            publish();
            return {200, statusBody()};
        }
        engine_.stop();
        opened_ = 0;
        phase_ = engine_.idle() ? Phase::Idle : Phase::Stopping;
        message_.clear();
        log::info("headless", "stop requested");
        publish();
        return {200, statusBody()};
    }

    void fail(std::string message) {
        log::warn("headless", "failed: " + message);
        phase_ = Phase::Failed;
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
        case Phase::Failed: status = engine::kSharedFrameError; text = "Veyra could not start: " + message_; break;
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
        return std::format(R"({{"state":{},"device":{},"preset":{},"fps":{},"width":{},"height":{},"statusText":{}}})",
                           jsonQuote(stateName(phase_)), jsonQuote(utf8(device_)), jsonQuote(utf8(currentPreset_)), fps, width_, height_,
                           jsonQuote(statusText_));
    }

    HWND window_;
    std::filesystem::path dataDir_;
    std::wstring session_;
    engine::EngineController engine_;
    ui::PlayerUiFacade facade_;
    std::wstring replayFile_;
    // Main thread only.
    engine::ChainSession session_store_;
    bool sessionWritable_ = true;
    ui::CapturePreferences capturePrefs_;
    engine::PlayerOptions options_;
    Phase phase_ = Phase::Idle;
    std::optional<PendingStart> pending_;
    uint64_t nextBusyCheck_ = 0;
    bool resolving_ = false;
    uint64_t opened_ = 0;
    std::wstring device_, currentPreset_;
    std::string message_, statusText_, headerText_;
    uint32_t headerStatus_ = 0xFFFFFFFFu;
    double fps_ = 0;
    uint32_t width_ = 0, height_ = 0;
    std::atomic<bool> quitting_{false};
    // Shared with the control thread.
    std::mutex cacheMutex_;
    std::string statusJson_ = R"({"state":"idle"})";
    std::wstring selectedDevice_;
};

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    auto* host = reinterpret_cast<Host*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (host) {
        if (message == kCommandMessage) { host->runCommand(l); return 0; }
        if (message == WM_TIMER && w == kTickTimer) { host->tick(); return 0; }
        if (message == kQuitMessage) { PostQuitMessage(0); return 0; }
    }
    if (message == WM_CLOSE) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(window, message, w, l);
}

void writeReadyLine(const std::string& line) {
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        const auto text = line + "\n";
        WriteFile(out, text.data(), DWORD(text.size()), &written, nullptr);
        FlushFileBuffers(out);
        CloseHandle(out); // stdout closes after the ready line
        SetStdHandle(STD_OUTPUT_HANDLE, nullptr);
    }
}

// Follows the app: when its process ends, Veyra stops and exits.
void watchParent(DWORD pid, HWND window) {
    const HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!parent) {
        log::warn("headless", std::format("parent process {} not found; exiting", pid));
        PostMessageW(window, kQuitMessage, 0, 0);
        return;
    }
    std::thread([parent, window] {
        WaitForSingleObject(parent, INFINITE);
        CloseHandle(parent);
        log::info("headless", "parent process ended; exiting");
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
    // The token never appears on the command line, in a log or in a response.
    auto token = headless::readTokenLine(GetStdHandle(STD_INPUT_HANDLE));
    if (const HANDLE in = GetStdHandle(STD_INPUT_HANDLE); in && in != INVALID_HANDLE_VALUE) {
        CloseHandle(in);
        SetStdHandle(STD_INPUT_HANDLE, nullptr);
    }
    if (!token) {
        writeReadyLine(R"({"ready":false,"error":"no valid token on stdin"})");
        return 2;
    }
    const auto dataDir = arguments.dataDir.empty() ? runtime::userDataDirectory() / L"user-data-2.0.0" : arguments.dataDir;
    std::error_code ec;
    std::filesystem::create_directories(dataDir, ec);
    Logger::instance().setConsoleEnabled(false);
    Logger::instance().startAsync();
    Logger::instance().setRotation(16ull << 20, 64ull << 20);
    Logger::instance().openFile((dataDir / L"headless.log").wstring(), true);
    log::info("headless", std::format("start pid={} session={} requestedPort={} parent={}", GetCurrentProcessId(), utf8(arguments.session),
                                      arguments.controlPort, arguments.parentPid));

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
    int exitCode = 0;
    bool idle = true;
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
            if (arguments.parentPid) watchParent(arguments.parentPid, window);
            writeReadyLine(std::format(R"({{"ready":true,"port":{}}})", server.port()));
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (token) SecureZeroMemory(token->data(), token->size());
        idle = host->shutdown();
        server.stop();
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        log::info("headless", std::format("exit code={}", exitCode));
        Logger::instance().flush();
        if (!idle) {
            // The engine thread is still inside a driver call: end now rather than
            // wait on it (the app expects the exit within 2 s).
            Logger::instance().closeFile();
            TerminateProcess(GetCurrentProcess(), UINT(exitCode));
        }
    }
    DestroyWindow(window);
    Logger::instance().closeFile();
    return exitCode;
}
