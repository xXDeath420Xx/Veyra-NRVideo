#pragma once
// CertiFried build: the parts of veyra-headless.exe that need neither the engine nor
// Qt, so they build and test in a bare configure (tests/unit/HeadlessControlTests.cpp):
// the command line, the stdin token, a small JSON reader and writer, Veyra's QML
// preference fields the headless mode reads, and the local control server.
//
// Control server rules (CertiFried Studio spec 10.5):
//   * binds 127.0.0.1 only;
//   * Host must be exactly 127.0.0.1:<port>, else 403 (DNS rebinding);
//   * a browser request (Origin or Sec-Fetch-* headers) is refused with 403;
//   * every request needs "Authorization: Bearer <token>", else 401;
//   * bounded framing: headers up to 8 KiB, body up to 64 KiB, 5 s to send it;
//   * the token is never logged or echoed.
#include <winsock2.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

namespace veyra::headless {

// --- command line -----------------------------------------------------------
// veyra-headless.exe --session <16hex> --control-port <0..65535> [--data-dir <dir>] [--parent-pid <pid>]
//                    [--runtime-root <Veyra version folder>]
struct Arguments {
    std::wstring session;               // 16 hex digits: names the shared-output objects
    uint16_t controlPort = 0;           // 0: any free port, reported on the ready line
    std::filesystem::path dataDir;      // empty: Veyra's own profile folder
    DWORD parentPid = 0;                // 0: no parent to follow
    std::filesystem::path runtimeRoot;  // empty: none given (nothing can be enhanced)
};
bool validSession(std::wstring_view session);
// --runtime-root: a local absolute path "X:\..." (either slash), at most 1024 characters, no
// "." or ".." part, no other ":" (alternate data streams), no UNC or "\\?\" / "\\.\" form, no
// control characters, no part ending in a dot or a space, not a drive root alone. Vendor DLLs are loaded from it.
bool validRuntimeRoot(std::wstring_view path);
// "C:\a\" -> "C:\a" (a drive root keeps its separator).
std::filesystem::path withoutTrailingSeparators(std::filesystem::path path);
// Whether `child` is `parent` or inside it, after resolving both (junctions, 8.3 names, case).
bool pathInside(const std::filesystem::path& child, const std::filesystem::path& parent);
// With --runtime-root, --data-dir is required and must not be inside the runtime root
// (nothing is written into the Veyra install's version folder).
bool parseArguments(std::span<const std::wstring> args, Arguments& out, std::string& error);

// --- vendor runtimes ----------------------------------------------------------
// Which vendor runtime families a Veyra install offers, in the layout of its version
// folder (runtime::localRuntimeDirectory() and runtime::localDataDirectory() under
// --runtime-root). Only file presence; nothing is loaded.
//   NVIDIA: <runtimeDir>\..\config\ngx-local.json and an NGX feature DLL in <runtimeDir>
//   AMD:    <dataDir>\amd\fidelityfx\amd_fidelityfx_loader_dx12.dll
//   Intel:  <dataDir>\intel\experimental\libxess.dll or libxess_fg.dll
struct VendorRuntimes {
    bool nvidia = false, amd = false, intel = false;
    bool any() const { return nvidia || amd || intel; }
};
VendorRuntimes findVendorRuntimes(const std::filesystem::path& runtimeDir, const std::filesystem::path& dataDir);
// "NVIDIA, Intel" for the families that are absent; empty when all are present.
std::string missingRuntimeNames(const VendorRuntimes& found);

// --- token ------------------------------------------------------------------
// One line on stdin ("\n" or "\r\n"). 16..256 characters of [A-Za-z0-9-_.~+/=].
bool validToken(std::string_view token);
std::optional<std::string> readTokenLine(HANDLE input);

// --- JSON -------------------------------------------------------------------
struct JsonValue;
using JsonObject = std::map<std::string, JsonValue, std::less<>>;
using JsonArray = std::vector<JsonValue>;
struct JsonValue {
    std::variant<std::nullptr_t, bool, double, std::string, std::shared_ptr<JsonArray>, std::shared_ptr<JsonObject>> v = nullptr;
    bool isObject() const { return std::holds_alternative<std::shared_ptr<JsonObject>>(v); }
    bool isString() const { return std::holds_alternative<std::string>(v); }
    bool isBool() const { return std::holds_alternative<bool>(v); }
    const JsonObject* object() const { return isObject() ? std::get<std::shared_ptr<JsonObject>>(v).get() : nullptr; }
    const std::string* string() const { return isString() ? &std::get<std::string>(v) : nullptr; }
    // Member lookup on an object; nullptr when this is not an object or the key is absent.
    const JsonValue* find(std::string_view key) const;
};
// Strict RFC 8259 (UTF-8 in, \u escapes decoded to UTF-8), at most 64 levels deep.
std::optional<JsonValue> parseJson(std::string_view text);
// A quoted JSON string; `utf8` is expected to be UTF-8 already.
std::string jsonQuote(std::string_view utf8);

std::string utf8(std::wstring_view wide);
std::wstring wide(std::string_view utf8);

// --- Veyra's QML preferences (read only) -------------------------------------
// The GUI owns qml-preferences.v1.json; the headless mode only reads two fields.
struct QmlPreferences {
    bool readable = false;            // false: missing or damaged file; defaults stand
    std::string lastSourceKind;       // "capture", "file", "screen", "ps5", ...
    std::string lastSourceLabel;
    bool autoResume = false;
};
QmlPreferences readQmlPreferences(const std::filesystem::path& file);

// --- control server ---------------------------------------------------------
struct HttpRequest {
    std::string method;   // "GET" / "POST"
    std::string path;     // "/status"
    std::string body;     // raw bytes, JSON when present
};
struct HttpResponse {
    int status = 200;
    std::string body = "{}"; // JSON
};
using HttpHandler = std::function<HttpResponse(const HttpRequest&)>;
// Short status reason for a code ("Unauthorized").
const char* httpReason(int status);

class ControlServer {
public:
    // Connections served at once; more are answered 503 at once. A stalled client
    // holds one of these for at most 5 s and never delays the others.
    static constexpr unsigned kMaxConnections = 8;
    ControlServer();
    ~ControlServer();
    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;
    // Listens on 127.0.0.1:port (0 = any free port). Each connection is served on
    // its own thread; the handler runs there and must be thread-safe.
    bool start(uint16_t port, std::string token, HttpHandler handler, std::string& error);
    uint16_t port() const { return port_; }
    // Closes the listener and shuts down every open connection, then waits up to
    // `timeout` for the threads. False: a handler is still running; the object
    // must then outlive it (veyra-headless ends the process instead).
    bool stop(std::chrono::milliseconds timeout = std::chrono::milliseconds(1000));
    // Exposed for the unit tests: the decision for one raw request, without sockets.
    HttpResponse handle(std::string_view raw) const;

private:
    void acceptLoop();
    void serve(SOCKET client);
    std::atomic<SOCKET> listener_{INVALID_SOCKET};
    uint16_t port_ = 0;
    std::string token_;
    HttpHandler handler_;
    std::atomic<bool> stopping_{false};
    std::mutex mutex_;
    std::condition_variable changed_;
    HANDLE stopEvent_ = nullptr;   // set by stop(): wakes every connection wait
    unsigned workers_ = 0;         // serving threads alive (mutex_)
    bool accepting_ = false;       // accept thread alive (mutex_)
    std::thread acceptThread_;
    bool wsa_ = false;
};

// Writes "HTTP/1.1 <status> ..." with the JSON body; Connection: close.
std::string formatResponse(const HttpResponse& response);

} // namespace veyra::headless
