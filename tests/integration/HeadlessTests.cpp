// CertiFried build: integration test for veyra-headless.exe. Runs the real
// executable as a child process, the way the CertiFried Studio app does: token on
// stdin, ready line on stdout, control over 127.0.0.1, frames read from the
// shared-memory header. The source is the file-replay test source the engine's
// own integration tests use (captureReplayForTest), fed a generated Y4M pattern;
// the GPU is WARP on CI (VEYRA_TEST_ALLOW_WARP). No capture card or NGX needed.
//
//   veyra_headless_tests.exe [--exe <veyra-headless-test.exe>] [--work <folder>]
// The test build of the program (VEYRA_ENABLE_TEST_SWITCHES) honours the
// VEYRA_TEST_* switches this test sets; the shipped veyra-headless.exe does not.
//   veyra_headless_tests.exe --idle-parent      (internal: a parent to kill)
#include "../../apps/veyra-headless/HeadlessControl.h"

#include "CapturePreferenceStore.h"
#include "veyra/base/InstanceWindow.h"
#include "veyra/engine/EffectChain.h"
#include "veyra/engine/PresetLibrary.h"
#include "veyra/engine/PresetStore.h"
#include "veyra/engine/SharedFrameHeader.h"

#include <ws2tcpip.h>

#include <chrono>
#include <cstdio>
#include <format>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace veyra;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {
int passed = 0, failures = 0;
bool check(bool ok, const std::string& what) {
    (ok ? passed : failures)++;
    std::cout << (ok ? "PASS " : "FAIL ") << what << std::endl;
    return ok;
}
using Clock = std::chrono::steady_clock;
double seconds(Clock::time_point since) { return std::chrono::duration<double>(Clock::now() - since).count(); }

constexpr char kBusyText[] = "Veyra's window is open. Close it to use Veyra inside CertiFried Studio.";
constexpr char kInstallText[] = "Install Veyra to use this.";
constexpr wchar_t kPresetName[] = L"CertiFried test (no effects)";

std::string randomHex(size_t digits) {
    std::random_device device;
    std::mt19937_64 random((uint64_t(device()) << 32) ^ device() ^ GetTickCount64() ^ GetCurrentProcessId());
    std::string out;
    constexpr char hex[] = "0123456789abcdef";
    while (out.size() < digits) out += hex[random() & 15];
    return out;
}

// A moving gradient, so consecutive frames always differ.
bool writePattern(const fs::path& file, unsigned width, unsigned height, unsigned frames) {
    std::ofstream out(file, std::ios::binary);
    out << "YUV4MPEG2 W" << width << " H" << height << " F30:1 Ip A1:1 C420\n";
    std::vector<char> y(size_t(width) * height), uv(size_t(width / 2) * (height / 2));
    for (unsigned f = 0; f < frames; ++f) {
        for (unsigned row = 0; row < height; ++row)
            for (unsigned col = 0; col < width; ++col) y[size_t(row) * width + col] = char((col + row + f * 4) & 0xFF);
        out << "FRAME\n";
        out.write(y.data(), std::streamsize(y.size()));
        std::fill(uv.begin(), uv.end(), char(96 + (f % 64)));
        out.write(uv.data(), std::streamsize(uv.size()));
        std::fill(uv.begin(), uv.end(), char(160 - (f % 64)));
        out.write(uv.data(), std::streamsize(uv.size()));
    }
    return bool(out);
}

struct Reply {
    int status = 0;
    std::string body;
    std::optional<headless::JsonValue> json() const { return headless::parseJson(body); }
    std::string field(std::string_view key) const {
        const auto j = json();
        const auto* v = j ? j->find(key) : nullptr;
        return v && v->string() ? *v->string() : std::string{};
    }
    double number(std::string_view key) const {
        const auto j = json();
        const auto* v = j ? j->find(key) : nullptr;
        return v && std::holds_alternative<double>(v->v) ? std::get<double>(v->v) : -1;
    }
};

Reply http(uint16_t port, std::string_view method, std::string_view path, const std::string& token, std::string host = {},
           std::string_view body = {}) {
    if (host.empty()) host = "127.0.0.1:" + std::to_string(port);
    std::string request = std::string(method) + " " + std::string(path) + " HTTP/1.1\r\nHost: " + host + "\r\n";
    if (!token.empty()) request += "Authorization: Bearer " + token + "\r\n";
    if (!body.empty()) request += "Content-Type: application/json\r\n";
    request += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + std::string(body);
    Reply reply;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    DWORD timeout = 20000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
        send(s, request.data(), int(request.size()), 0);
        std::string raw;
        char buffer[4096];
        for (int n; (n = recv(s, buffer, sizeof(buffer), 0)) > 0;) raw.append(buffer, size_t(n));
        if (raw.size() > 12) reply.status = std::atoi(raw.substr(9, 3).c_str());
        if (const auto end = raw.find("\r\n\r\n"); end != std::string::npos) reply.body = raw.substr(end + 4);
    }
    closesocket(s);
    return reply;
}

struct Child {
    HANDLE process = nullptr;
    DWORD pid = 0;
    uint16_t port = 0;
    std::string ready;
    bool stdoutClosed = false;
    ~Child() {
        if (process) {
            if (WaitForSingleObject(process, 0) == WAIT_TIMEOUT) TerminateProcess(process, 99);
            CloseHandle(process);
        }
    }
};

// Starts veyra-headless.exe as the app does: token on stdin, one ready line on stdout.
bool launch(const fs::path& exe, const std::wstring& arguments, const std::string& token, Child& child) {
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE inRead = nullptr, inWrite = nullptr, outRead = nullptr, outWrite = nullptr;
    if (!CreatePipe(&inRead, &inWrite, &inherit, 0) || !CreatePipe(&outRead, &outWrite, &inherit, 0)) return false;
    SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
    const HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inRead;
    si.hStdOutput = outWrite;
    si.hStdError = nul;
    std::wstring command = L"\"" + exe.wstring() + L"\" " + arguments;
    PROCESS_INFORMATION pi{};
    const bool created = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(inRead);
    CloseHandle(outWrite);
    CloseHandle(nul);
    if (!created) {
        std::cout << "CreateProcess failed " << GetLastError() << std::endl;
        CloseHandle(inWrite);
        CloseHandle(outRead);
        return false;
    }
    CloseHandle(pi.hThread);
    child.process = pi.hProcess;
    child.pid = pi.dwProcessId;
    const std::string line = token + "\n";
    DWORD written = 0;
    WriteFile(inWrite, line.data(), DWORD(line.size()), &written, nullptr);
    CloseHandle(inWrite);
    // Read the ready line, then wait for end of file (stdout closed), on a thread
    // so a silent child cannot hang the test.
    struct Shared {
        std::string ready;
        bool eof = false;
        HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE line = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    };
    auto shared = std::make_shared<Shared>();
    std::thread([outRead, shared] {
        char c = 0;
        DWORD n = 0;
        bool newline = false;
        while (ReadFile(outRead, &c, 1, &n, nullptr) && n == 1) {
            if (!newline) {
                if (c == '\n') { newline = true; SetEvent(shared->line); }
                else shared->ready += c;
            }
        }
        shared->eof = true;
        SetEvent(shared->line);
        SetEvent(shared->done);
        CloseHandle(outRead);
    }).detach();
    if (WaitForSingleObject(shared->line, 30000) != WAIT_OBJECT_0) return false;
    child.ready = shared->ready;
    child.stdoutClosed = WaitForSingleObject(shared->done, 5000) == WAIT_OBJECT_0 && shared->eof;
    const auto json = headless::parseJson(child.ready);
    const auto* ready = json ? json->find("ready") : nullptr;
    const auto* port = json ? json->find("port") : nullptr;
    if (!ready || !ready->isBool() || !std::get<bool>(ready->v) || !port || !std::holds_alternative<double>(port->v)) return false;
    child.port = uint16_t(std::get<double>(port->v));
    return child.port != 0;
}

struct Header {
    HANDLE mapping = nullptr;
    const volatile engine::SharedFrameHeader* h = nullptr;
    explicit Header(const std::string& session) {
        mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, (L"Local\\CertiFriedVeyra-" + headless::wide(session)).c_str());
        if (mapping) h = static_cast<const volatile engine::SharedFrameHeader*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(engine::SharedFrameHeader)));
    }
    ~Header() {
        if (h) UnmapViewOfFile(const_cast<engine::SharedFrameHeader*>(h));
        if (mapping) CloseHandle(mapping);
    }
    uint64_t frames() const { return h ? engine::sharedLoad(h->frameCounter) : 0; }
    uint32_t status() const { return h ? engine::sharedLoad(h->status) : 0xFFFFFFFFu; }
    uint32_t producer() const { return h ? engine::sharedLoad(h->producerAlive) : 0xFFFFFFFFu; }
    std::string text() const {
        if (!h) return {};
        char copy[sizeof(h->statusText)]{};
        for (size_t i = 0; i + 1 < sizeof(copy); ++i) copy[i] = h->statusText[i];
        return copy;
    }
};

bool waitFor(const std::function<bool()>& condition, std::chrono::milliseconds limit) {
    const auto deadline = Clock::now() + limit;
    while (Clock::now() < deadline) {
        if (condition()) return true;
        std::this_thread::sleep_for(50ms);
    }
    return condition();
}

std::string readFile(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Connects and sends half a request line, then stays silent.
SOCKET connectStalled(uint16_t port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    send(s, "GET /status HTTP/1.1\r\n", 22, 0);
    return s;
}

// Names and write times of a folder's files, without the log.
std::map<std::wstring, fs::file_time_type> snapshotFolder(const fs::path& dir) {
    std::map<std::wstring, fs::file_time_type> out;
    for (const auto& e : fs::directory_iterator(dir))
        if (e.path().filename() != L"headless.log") out[e.path().filename().wstring()] = e.last_write_time();
    return out;
}

bool logClean(const fs::path& log, const std::string& token) {
    std::ifstream in(log, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return !text.empty() && text.find(token) == std::string::npos;
}

void seedPreset(const fs::path& dataDir) {
    engine::PresetLibrary library(dataDir / L"presets.v1");
    library.setIncludeBuiltins(false);
    library.load();
    engine::PresetEntry entry;
    entry.name = kPresetName;
    entry.kind = engine::ChainMode::List;
    entry.contents = engine::presetContentMask(engine::PresetContent::Chain);
    entry.chain = engine::toChain(engine::EnhancementSettings{});
    check(library.put(entry, true), "seed a list preset in the test profile");
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wstring_view(argv[1]) == L"--idle-parent") {
        Sleep(INFINITE);
        return 0;
    }
    fs::path self(argv[0]);
    {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        self = path;
    }
    fs::path exe = self.parent_path() / L"veyra-headless-test.exe";
    fs::path work = fs::temp_directory_path() / (L"veyra-headless-it-" + std::to_wstring(GetCurrentProcessId()));
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::wstring_view(argv[i]) == L"--exe") exe = argv[i + 1];
        else if (std::wstring_view(argv[i]) == L"--work") work = argv[i + 1];
    }
    if (!fs::exists(exe)) {
        std::cout << "veyra-headless-test.exe not found: " << exe.string() << std::endl;
        return 2;
    }
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    std::error_code ec;
    fs::remove_all(work, ec);
    fs::create_directories(work / L"data1");
    fs::create_directories(work / L"data2");
    fs::create_directories(work / L"data3");
    fs::create_directories(work / L"data0");
    // A stand-in for the user's Veyra version folder: one vendor runtime file (never
    // loaded: the test preset has no effects). Only its presence is checked.
    const auto stubRoot = work / L"veyra-install" / L"versions" / L"2.2.5";
    const auto stubRuntime = stubRoot / L"runtime_local" / L"amd" / L"fidelityfx" / L"amd_fidelityfx_loader_dx12.dll";
    fs::create_directories(stubRuntime.parent_path());
    { std::ofstream(stubRuntime, std::ios::binary) << "stub"; }
    const auto rootArg = L" --runtime-root \"" + stubRoot.wstring() + L"\"";
    const auto pattern = work / L"pattern.y4m";
    // 256x144 at 30 fps for 40 s: longer than the test, so the end of the file
    // never stands in for a stop.
    check(writePattern(pattern, 256, 144, 1200), "generate the Y4M test pattern");
    SetEnvironmentVariableW(L"VEYRA_TEST_ALLOW_WARP", L"1");
    SetEnvironmentVariableW(L"VEYRA_TEST_HEADLESS_REPLAY", pattern.c_str());
    const std::string token = randomHex(48);

    // --- run 0: no Veyra install (--runtime-root) -------------------------------
    // Without vendor runtimes the status says to install Veyra and starts are refused,
    // also autoResume; a runtime that appears later is seen at the next start.
    {
        const auto data = work / L"data0";
        {
            std::ofstream prefs(data / L"qml-preferences.v1.json", std::ios::binary);
            prefs << R"({"autoResume": true, "lastSource": {"kind": "capture", "label": "Test"}})";
        }
        const auto missingRoot = work / L"no-such-veyra" / L"versions" / L"2.2.5";
        const auto emptyRoot = work / L"empty-veyra" / L"versions" / L"2.2.5";
        fs::create_directories(emptyRoot);
        const std::wstring variants[] = {L"", L" --runtime-root \"" + missingRoot.wstring() + L"\"", L" --runtime-root \"" + emptyRoot.wstring() + L"\""};
        const char* names[] = {"no --runtime-root", "a runtime root that does not exist", "a runtime root without runtimes"};
        for (size_t v = 0; v < std::size(variants); ++v) {
            const auto session = randomHex(16);
            Child child;
            const auto launchArgs = L"--session " + headless::wide(session) + L" --control-port 0 --data-dir \"" + data.wstring() + L"\"" + variants[v];
            if (!check(launch(exe, launchArgs, token, child), std::format("ready with {}", names[v]))) {
                std::cout << "ready line: " << child.ready << std::endl;
                continue;
            }
            const auto port = child.port;
            Header header(session);
            auto status = http(port, "GET", "/status", token);
            check(status.field("state") == "error" && status.field("errorCode") == "runtime_missing" && status.field("statusText") == kInstallText,
                  std::format("{}: status error / runtime_missing / install text: {}", names[v], status.body));
            check(header.status() == engine::kSharedFrameError && header.text() == kInstallText, std::format("{}: header shows the install text", names[v]));
            auto reply = http(port, "POST", "/start", token, {}, "{}");
            check(reply.status == 409 && reply.field("error") == "runtime_missing", std::format("{}: start refused with 409 runtime_missing: {}", names[v], reply.body));
            std::this_thread::sleep_for(1000ms);
            check(header.frames() == 0, std::format("{}: no frames (autoResume and start did not open the device)", names[v]));
            reply = http(port, "POST", "/stop", token);
            check(reply.status == 200 && reply.field("errorCode") == "runtime_missing", std::format("{}: stop keeps reporting the missing install: {}", names[v], reply.body));
            check(http(port, "GET", "/presets", token).status == 200, std::format("{}: other requests still work", names[v]));
            if (v == 2) {
                const auto late = emptyRoot / L"runtime_local" / L"intel" / L"experimental" / L"libxess_fg.dll";
                fs::create_directories(late.parent_path());
                { std::ofstream(late, std::ios::binary) << "stub"; }
                reply = http(port, "POST", "/start", token, {}, "{}");
                check(reply.status == 202 && reply.field("state") == "starting", "a runtime installed later is seen at the next start: " + reply.body);
                check(waitFor([&] { return http(port, "GET", "/status", token).field("state") == "running"; }, 10s), "and the capture runs");
                http(port, "POST", "/stop", token);
            }
            check(http(port, "POST", "/quit", token).status == 200 && WaitForSingleObject(child.process, 2000) == WAIT_OBJECT_0,
                  std::format("{}: quits within 2 s", names[v]));
        }
        check(!fs::exists(work / L"no-such-veyra"), "a runtime root that does not exist is not created");
        // Nothing is written under the version folder: no default profile there.
        const std::pair<std::wstring, const char*> refused[] = {
            {L" --runtime-root \"" + stubRoot.wstring() + L"\"", "--runtime-root without --data-dir"},
            {L" --data-dir \"" + (stubRoot / L"runtime_local" / L"user-data-2.0.0").wstring() + L"\" --runtime-root \"" + stubRoot.wstring() + L"\"",
             "--data-dir inside --runtime-root"},
        };
        for (const auto& [args, name] : refused) {
            Child child;
            const bool ready = launch(exe, L"--session " + headless::wide(randomHex(16)) + L" --control-port 0" + args, token, child);
            DWORD code = 99;
            if (child.process && WaitForSingleObject(child.process, 5000) == WAIT_OBJECT_0) GetExitCodeProcess(child.process, &code);
            check(!ready && child.ready.find("\"ready\":false") != std::string::npos && code == 2,
                  std::format("{}: ready false and exit 2: {}", name, child.ready));
        }
        check(!fs::exists(stubRoot / L"runtime_local" / L"user-data-2.0.0") && !fs::exists(stubRoot / L"headless.log"),
              "nothing was created in the runtime root");
        check(readFile(data / L"headless.log").find("vendor runtimes: root=none") != std::string::npos, "the log names the missing root");
    }

    // --- run 1: control, preset, start/stop, device busy, quit -------------------
    {
        const auto data = work / L"data1";
        seedPreset(data);
        const auto session = randomHex(16);
        Child child;
        const auto launchArgs = L"--session " + headless::wide(session) + L" --control-port 0 --data-dir \"" + data.wstring() + L"\"" + rootArg;
        if (!check(launch(exe, launchArgs, token, child), "ready line {\"ready\":true,\"port\":p} on stdout")) {
            std::cout << "ready line: " << child.ready << std::endl;
            return 1;
        }
        check(child.stdoutClosed, "stdout closes after the ready line");
        const auto port = child.port;

        auto wrong = http(port, "GET", "/status", std::string(48, 'f'));
        check(wrong.status == 401, "a wrong token gets 401");
        check(wrong.body.find(token) == std::string::npos, "401 does not echo the token");
        check(http(port, "GET", "/status", {}).status == 401, "no token gets 401");
        check(http(port, "GET", "/status", token, "localhost:" + std::to_string(port)).status == 403, "a wrong Host gets 403");
        check(http(port, "GET", "/status", token, "127.0.0.1:" + std::to_string(port + 1)).status == 403, "a Host with another port gets 403");

        Header header(session);
        check(header.h && engine::sharedLoad(header.h->magic) == engine::kSharedFrameMagic && header.h->version == engine::kSharedFrameVersion,
              "shared header exists for the session");
        check(header.producer() == child.pid, "header names the headless process as producer");
        check(header.status() == engine::kSharedFrameNoSignal, "idle header status is no_signal");

        auto status = http(port, "GET", "/status", token);
        check(status.status == 200 && status.field("state") == "idle", "status starts idle: " + status.body);
        const auto j = status.json();
        check(j && j->find("device") && j->find("preset") && j->find("fps") && j->find("width") && j->find("height") && j->find("statusText") &&
                  j->find("errorCode") && status.field("errorCode").empty(),
              "status has state, device, preset, fps, width, height, statusText and an empty errorCode");

        const auto presets = http(port, "GET", "/presets", token);
        check(presets.status == 200 && presets.body.find(headless::utf8(kPresetName)) != std::string::npos, "presets lists the profile's preset: " + presets.body);
        auto devices = http(port, "GET", "/devices", token);
        check(devices.status == 200 && devices.json() && devices.json()->find("stale") && devices.json()->find("refreshing"),
              "devices answers from its cache with stale/refreshing flags: " + devices.body);
        check(waitFor([&] {
                  devices = http(port, "GET", "/devices", token);
                  return devices.body.find("test-replay") != std::string::npos && devices.body.find("\"refreshing\":false") != std::string::npos;
              }, 5s),
              "devices lists the test source after the background refresh: " + devices.body);

        check(http(port, "POST", "/preset", token, {}, R"({"name":"no such preset"})").status == 404, "unknown preset gets 404");
        auto applied = http(port, "POST", "/preset", token, {}, "{\"name\":" + headless::jsonQuote(headless::utf8(kPresetName)) + "}");
        check(applied.status == 200 && applied.body.find("\"saved\":true") != std::string::npos, "preset applies and is saved: " + applied.body);
        check(fs::exists(data / L"chain-session.v1"), "the preset is written to Veyra's chain session file");
        check(http(port, "GET", "/status", token).field("preset") == headless::utf8(kPresetName), "status names the applied preset");

        // start -> running within 10 s
        const auto started = Clock::now();
        auto reply = http(port, "POST", "/start", token, {}, "{}");
        check(reply.status == 202 && reply.field("state") == "starting", "start answers 202 at once with state starting: " + reply.body);
        const bool running = waitFor([&] { return http(port, "GET", "/status", token).field("state") == "running"; }, 10s);
        check(running, std::format("status shows running within 10 s ({:.1f} s)", seconds(started)));
        if (!running) std::cout << "status: " << http(port, "GET", "/status", token).body << std::endl;

        // shared frames counter advances
        const auto before = header.frames();
        // Measured first: check()'s arguments are not evaluated left to right.
        const bool advanced = waitFor([&] { return header.frames() >= before + 10; }, 5s);
        check(advanced, std::format("shared frame counter advances ({} -> {})", before, header.frames()));
        check(header.status() == engine::kSharedFrameOk, "running header status is ok");
        status = http(port, "GET", "/status", token);
        check(status.number("width") > 0 && status.number("height") > 0 && uint32_t(status.number("width")) == header.h->width &&
                  uint32_t(status.number("height")) == header.h->height,
              "status reports the shared frame size: " + status.body);
        check(status.field("device") == "Test pattern (file replay)", "status names the device");
        check(waitFor([&] { return http(port, "GET", "/status", token).number("fps") > 0; }, 4s), "status reports a measured fps");
        check(fs::exists(data / L"ui-session.v1"), "the start is remembered in Veyra's ui-session.v1");

        // stop -> counter stops
        reply = http(port, "POST", "/stop", token);
        check(reply.status == 200, "stop accepted");
        check(waitFor([&] { return http(port, "GET", "/status", token).field("state") == "idle"; }, 5s), "status returns to idle after stop");
        const auto stopped = header.frames();
        std::this_thread::sleep_for(1500ms);
        check(header.frames() == stopped, std::format("shared frame counter stops after stop ({} -> {})", stopped, header.frames()));
        check(header.status() == engine::kSharedFrameNoSignal, "stopped header status is no_signal");

        // A Veyra window owning the profile: device_busy, the device stays closed.
        {
            const HANDLE lock = CreateMutexW(nullptr, TRUE, instance::profileKey(data).c_str());
            reply = http(port, "POST", "/start", token, {}, "{}");
            check(reply.status == 200 && reply.field("state") == "device_busy", "start while the window holds the profile reports device_busy: " + reply.body);
            status = http(port, "GET", "/status", token);
            check(status.field("state") == "device_busy" && status.field("statusText") == kBusyText && status.field("errorCode") == "device_busy",
                  "status text tells the user to close the window; errorCode device_busy");
            check(header.status() == engine::kSharedFrameDeviceBusy && header.text() == kBusyText, "header status is device_busy with the text");
            check(http(port, "POST", "/preset", token, {}, "{\"name\":" + headless::jsonQuote(headless::utf8(kPresetName)) + "}").status == 409,
                  "presets are not changed while the window is open");
            const auto busyFrames = header.frames();
            std::this_thread::sleep_for(1000ms);
            check(header.frames() == busyFrames, "no frames while busy (device not opened)");
            ReleaseMutex(lock);
            CloseHandle(lock);
            check(waitFor([&] { return http(port, "GET", "/status", token).field("state") == "running"; }, 12s),
                  "the waiting capture starts once the window closes");
            http(port, "POST", "/stop", token);
            check(waitFor([&] { return http(port, "GET", "/status", token).field("state") == "idle"; }, 5s), "stopped again");
        }

        // A start that fails after its 202: state error, statusText and errorCode.
        {
            const auto failed = http(port, "POST", "/start", token, {}, R"({"device":"no such device"})");
            check(failed.status == 202, "a start for an unknown device is still accepted with 202: " + failed.body);
            Reply after;
            check(waitFor([&] { after = http(port, "GET", "/status", token); return after.field("state") == "error"; }, 5s) &&
                      after.field("errorCode") == "device_not_found" && after.field("statusText").find("not connected") != std::string::npos,
                  "the failure surfaces as state error with errorCode device_not_found: " + after.body);
            check(header.status() == engine::kSharedFrameError, "header status is error");
            const auto cleared = http(port, "POST", "/stop", token);
            check(cleared.field("state") == "idle" && cleared.field("errorCode").empty(), "stop clears the error: " + cleared.body);
        }

        // A client that connects and never finishes its request: other requests are
        // still answered at once, and it does not hold up the exit.
        const SOCKET stalled = connectStalled(port);
        const auto statusAt = Clock::now();
        check(http(port, "GET", "/status", token).status == 200 && seconds(statusAt) < 0.5,
              std::format("status answers at once while a client stalls ({:.3f} s)", seconds(statusAt)));
        reply = http(port, "POST", "/quit", token);
        check(reply.status == 200, "quit accepted (with the stalled client still connected)");
        const auto quitAt = Clock::now();
        const bool quit = WaitForSingleObject(child.process, 2000) == WAIT_OBJECT_0;
        check(quit, std::format("quit exits within 2 s ({:.2f} s)", seconds(quitAt)));
        DWORD code = 99;
        GetExitCodeProcess(child.process, &code);
        check(code == 0, "quit exit code 0");
        check(header.producer() == 0, "header producerAlive is 0 after exit");
        check(logClean(data / L"headless.log", token), "headless.log exists and never contains the token");
        closesocket(stalled);
    }

    // --- run 2: autoResume from the window's preferences, parent-pid exit ---------
    {
        const auto data = work / L"data2";
        {
            std::ofstream prefs(data / L"qml-preferences.v1.json", std::ios::binary);
            prefs << R"({"autoResume": true, "lastSource": {"kind": "capture", "label": "Test"}})";
        }
        // A ui-session.v1 this build cannot read: it must survive untouched.
        const std::string damaged = "not a Veyra ui session\n";
        { std::ofstream(data / L"ui-session.v1", std::ios::binary) << damaged; }
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION parent{};
        std::wstring command = L"\"" + self.wstring() + L"\" --idle-parent";
        check(CreateProcessW(self.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &parent),
              "start a stand-in parent process");
        CloseHandle(parent.hThread);
        const auto session = randomHex(16);
        Child child;
        const auto launchArgs = L"--session " + headless::wide(session) + L" --control-port 0 --data-dir \"" + data.wstring() +
                                L"\" --parent-pid " + std::to_wstring(parent.dwProcessId) + rootArg;
        if (check(launch(exe, launchArgs, token, child), "second instance ready")) {
            Header header(session);
            const auto port = child.port;
            check(waitFor([&] { return http(port, "GET", "/status", token).field("state") == "running"; }, 10s),
                  "autoResume with a capture lastSource starts without /start");
            const auto before = header.frames();
            check(waitFor([&] { return header.frames() >= before + 10; }, 5s), "frames flow after autoResume");
            check(readFile(data / L"ui-session.v1") == damaged, "an unreadable ui-session.v1 is not overwritten by a start");
            const auto prefsBefore = fs::last_write_time(data / L"qml-preferences.v1.json");
            TerminateProcess(parent.hProcess, 0);
            const auto killed = Clock::now();
            const bool exited = WaitForSingleObject(child.process, 2000) == WAIT_OBJECT_0;
            check(exited, std::format("parent exit: headless stops and exits within 2 s ({:.2f} s)", seconds(killed)));
            check(header.producer() == 0, "header producerAlive is 0 after the parent-pid exit");
            check(fs::last_write_time(data / L"qml-preferences.v1.json") == prefsBefore, "qml-preferences.v1.json is only read");
            check(logClean(data / L"headless.log", token), "second headless.log never contains the token");
        }
        TerminateProcess(parent.hProcess, 0);
        CloseHandle(parent.hProcess);
    }

    // --- capture-preferences.v1: what counts as unreadable -------------------------
    {
        const auto dir = work / L"prefs";
        fs::create_directories(dir);
        ui::CapturePreferenceStore store(dir);
        check(store.tryLoad().has_value(), "a missing capture-preferences.v1 is valid (defaults)");
        check(store.save(ui::CapturePreferences{}) && store.tryLoad() && store.tryLoad()->videoPath.empty(),
              "a valid file with an empty videoPath loads (and stays writable)");
        { std::ofstream(dir / L"capture-preferences.v1", std::ios::binary) << "damaged"; }
        check(!store.tryLoad() && store.load().videoPath.empty(), "a damaged file is unreadable; load() still gives defaults");
    }

    // --- run 3: the window open at start-up, a slow driver, stop during a start ----
    // VEYRA_TEST_HEADLESS_STALL_MS makes every start preparation and device listing
    // wait 4 s first, like a capture driver that does not answer.
    {
        const auto data = work / L"data3";
        {
            std::ofstream prefs(data / L"qml-preferences.v1.json", std::ios::binary);
            prefs << R"({"autoResume": true, "lastSource": {"kind": "capture", "label": "Test"}})";
        }
        // An older preset store the window would migrate into presets.v1 at its start.
        {
            engine::PresetStore legacy(data / L"user-presets.v1");
            check(legacy.put(L"Legacy preset", engine::EnhancementSettings{}), "seed a legacy preset store");
        }
        const HANDLE lock = CreateMutexW(nullptr, TRUE, instance::profileKey(data).c_str());
        SetEnvironmentVariableW(L"VEYRA_TEST_HEADLESS_STALL_MS", L"4000");
        const auto session = randomHex(16);
        Child child;
        const auto launchArgs = L"--session " + headless::wide(session) + L" --control-port 0 --data-dir \"" + data.wstring() + L"\"" + rootArg;
        const bool ready = check(launch(exe, launchArgs, token, child), "third instance ready while the window holds the profile");
        SetEnvironmentVariableW(L"VEYRA_TEST_HEADLESS_STALL_MS", nullptr);
        if (ready) {
            Header header(session);
            const auto port = child.port;
            check(waitFor([&] { return http(port, "GET", "/status", token).field("state") == "device_busy"; }, 3s),
                  "autoResume waits as device_busy while the window is open");
            const auto folder = snapshotFolder(data);
            const auto presetsAt = Clock::now();
            const auto presets = http(port, "GET", "/presets", token);
            check(presets.status == 200 && seconds(presetsAt) < 0.5, "presets answers at once: " + presets.body);
            check(!fs::exists(data / L"presets.v1") && snapshotFolder(data) == folder,
                  "no preset migration or other write while the window is open (presets read only)");

            ReleaseMutex(lock);
            CloseHandle(lock);
            check(waitFor([&] { return http(port, "GET", "/status", token).field("state") == "starting"; }, 4s),
                  "once the window closes the waiting start is prepared (state starting)");
            const auto busyAt = Clock::now();
            const auto during = http(port, "GET", "/status", token);
            check(during.field("state") == "starting" && seconds(busyAt) < 0.3,
                  std::format("status answers at once while the driver is stuck ({:.3f} s)", seconds(busyAt)));
            auto reply = http(port, "POST", "/stop", token);
            check(reply.status == 200 && reply.field("state") == "idle", "stop during the start preparation: " + reply.body);
            // The stuck preparation finishes after 4 s; it must not open the device.
            std::this_thread::sleep_for(5500ms);
            const auto after = http(port, "GET", "/status", token);
            check(after.field("state") == "idle" && header.frames() == 0 && header.status() == engine::kSharedFrameNoSignal,
                  "a stopped start never opens the device: " + after.body);

            // Restart, then stop while the new start is still being prepared: the old
            // session must stop too (it keeps rendering until the new one opens).
            reply = http(port, "POST", "/start", token, {}, "{}");
            check(reply.status == 202 && waitFor([&] { return http(port, "GET", "/status", token).field("state") == "running"; }, 10s),
                  "a start through the slow preparation reaches running");
            const auto runningFrames = header.frames();
            check(waitFor([&] { return header.frames() >= runningFrames + 5; }, 5s), "frames flow before the restart");
            reply = http(port, "POST", "/start", token, {}, "{}");
            check(reply.status == 202 && reply.field("state") == "starting", "restart while running answers 202 starting: " + reply.body);
            const auto restartFrames = header.frames();
            check(waitFor([&] { return header.frames() >= restartFrames + 3; }, 3s), "the old session still renders while the restart is prepared");
            reply = http(port, "POST", "/stop", token);
            check(reply.status == 200, "stop during the restart");
            const bool released = waitFor([&] { return http(port, "GET", "/status", token).field("state") == "idle"; }, 5s);
            const auto stoppedAt = header.frames();
            std::this_thread::sleep_for(1500ms);
            check(released && header.frames() == stoppedAt && header.status() == engine::kSharedFrameNoSignal,
                  std::format("restart then stop: the engine stops and the frame counter stops ({} -> {})", stoppedAt, header.frames()));
            // The restart's preparation finishes later; it must not reopen the device.
            std::this_thread::sleep_for(3000ms);
            check(http(port, "GET", "/status", token).field("state") == "idle" && header.frames() == stoppedAt,
                  "the cancelled restart never reopens the device");

            reply = http(port, "POST", "/start", token, {}, "{}");
            check(reply.status == 202, "start answers 202 at once while the driver is stuck: " + reply.body);
            // More starts while one is prepared: no further preparation thread, they queue.
            const auto again = http(port, "POST", "/start", token, {}, "{}");
            const auto third = http(port, "POST", "/start", token, {}, "{}");
            check(again.status == 202 && third.status == 202, "further starts during a preparation answer 202 (queued)");
            const auto devicesAt = Clock::now();
            const auto devices = http(port, "GET", "/devices", token);
            check(devices.status == 200 && seconds(devicesAt) < 0.5, "devices answers at once while the driver is stuck: " + devices.body);
            const SOCKET stalled = connectStalled(port);
            reply = http(port, "POST", "/quit", token);
            const auto quitAt = Clock::now();
            const bool quit = WaitForSingleObject(child.process, 2000) == WAIT_OBJECT_0;
            check(reply.status == 200 && quit,
                  std::format("quit during a stuck driver call, with a stalled client, exits within 2 s ({:.2f} s)", seconds(quitAt)));
            check(header.producer() == 0, "header producerAlive is 0 after that exit");
            check(logClean(data / L"headless.log", token), "third headless.log never contains the token");
            check(readFile(data / L"headless.log").find("start queued behind the one being prepared") != std::string::npos,
                  "starts during a preparation are queued, not run in parallel");
            closesocket(stalled);
        } else {
            ReleaseMutex(lock);
            CloseHandle(lock);
        }
    }

    std::cout << passed << " passed, " << failures << " failed" << std::endl;
    if (!failures) fs::remove_all(work, ec);
    else std::cout << "logs kept in " << work.string() << std::endl;
    WSACleanup();
    return failures ? 1 : 0;
}
