// CertiFried build: unit tests for apps/veyra-headless/HeadlessControl (no engine,
// no GPU): command line, stdin token, JSON, the QML preference reader and the
// control server's request rules, over real loopback sockets as well.
#include "../../apps/veyra-headless/HeadlessControl.h"

#include <ws2tcpip.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace veyra::headless;

namespace {
int passed = 0, failed = 0;
void check(bool ok, const std::string& what) {
    (ok ? passed : failed)++;
    std::cout << (ok ? "PASS " : "FAIL ") << what << '\n';
}

std::string request(std::string_view method, std::string_view path, std::string_view host,
                    std::string_view auth, std::string_view extra = {}, std::string_view body = {}) {
    std::string r = std::string(method) + " " + std::string(path) + " HTTP/1.1\r\nHost: " + std::string(host) + "\r\n";
    if (!auth.empty()) r += "Authorization: " + std::string(auth) + "\r\n";
    r += extra;
    if (!body.empty()) r += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    return r + "\r\n" + std::string(body);
}

// One request over a real socket; returns the raw response.
std::string roundTrip(uint16_t port, const std::string& raw) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { closesocket(s); return {}; }
    send(s, raw.data(), int(raw.size()), 0);
    std::string out;
    char buf[4096];
    for (int n; (n = recv(s, buf, sizeof(buf), 0)) > 0;) out.append(buf, size_t(n));
    closesocket(s);
    return out;
}
int statusOf(const std::string& response) {
    return response.size() > 12 ? std::atoi(response.substr(9, 3).c_str()) : 0;
}

const std::string kToken = "0123456789abcdef0123456789ABCDEF";
} // namespace

int main() {
    // --- command line --------------------------------------------------------
    {
        Arguments a;
        std::string error;
        std::vector<std::wstring> args{L"--session", L"0123456789abcdef", L"--control-port", L"0",
                                       L"--data-dir", L"C:\\x y", L"--parent-pid", L"4242"};
        check(parseArguments(args, a, error) && a.session == L"0123456789abcdef" && a.controlPort == 0 &&
                  a.dataDir == L"C:\\x y" && a.parentPid == 4242,
              "full command line parses");
        std::vector<std::wstring> minimal{L"--session", L"ABCDEF0123456789", L"--control-port", L"51234"};
        check(parseArguments(minimal, a = {}, error) && a.controlPort == 51234 && a.dataDir.empty() && a.parentPid == 0,
              "data dir and parent pid are optional");
        check(!parseArguments(std::vector<std::wstring>{L"--control-port", L"0"}, a = {}, error), "session is required");
        check(!parseArguments(std::vector<std::wstring>{L"--session", L"0123456789abcdef"}, a = {}, error), "control port is required");
        check(!parseArguments(std::vector<std::wstring>{L"--session", L"0123456789abcdeg", L"--control-port", L"0"}, a = {}, error),
              "session must be hex");
        check(!parseArguments(std::vector<std::wstring>{L"--session", L"0123456789abcde", L"--control-port", L"0"}, a = {}, error),
              "session must be 16 digits");
        check(!parseArguments(std::vector<std::wstring>{L"--session", L"0123456789abcdef", L"--control-port", L"65536"}, a = {}, error),
              "port above 65535 refused");
        check(!parseArguments(std::vector<std::wstring>{L"--session", L"0123456789abcdef", L"--control-port", L"12x"}, a = {}, error),
              "port must be a number");
        check(!parseArguments(std::vector<std::wstring>{L"--session", L"0123456789abcdef", L"--control-port", L"0", L"--token", L"x"}, a = {}, error),
              "unknown switch refused (the token never comes from argv)");
        check(!parseArguments(std::vector<std::wstring>{L"--session", L"0123456789abcdef", L"--control-port", L"0", L"--parent-pid", L"0"}, a = {}, error),
              "parent pid 0 refused");
        check(!parseArguments(std::vector<std::wstring>{L"--session", L"0123456789abcdef", L"--control-port"}, a = {}, error),
              "switch without value refused");
    }
    // --- token ---------------------------------------------------------------
    {
        check(validToken(kToken), "hex token accepted");
        check(!validToken("short"), "short token refused");
        check(!validToken(std::string(257, 'a')), "overlong token refused");
        check(!validToken("0123456789abcdef 123"), "token with a space refused");
        HANDLE r = nullptr, w = nullptr;
        CreatePipe(&r, &w, nullptr, 0);
        const std::string line = kToken + "\r\nignored";
        DWORD written = 0;
        WriteFile(w, line.data(), DWORD(line.size()), &written, nullptr);
        CloseHandle(w);
        const auto token = readTokenLine(r);
        check(token && *token == kToken, "token read from one stdin line, CRLF stripped");
        CloseHandle(r);
        CreatePipe(&r, &w, nullptr, 0);
        CloseHandle(w);
        check(!readTokenLine(r), "empty stdin gives no token");
        CloseHandle(r);
        CreatePipe(&r, &w, nullptr, 0);
        const std::string bad = "not a token\n";
        WriteFile(w, bad.data(), DWORD(bad.size()), &written, nullptr);
        CloseHandle(w);
        check(!readTokenLine(r), "invalid token line refused");
        CloseHandle(r);
    }
    // --- JSON ----------------------------------------------------------------
    {
        const auto v = parseJson(R"({"a":"x\"y\u00e9\ud83d\ude00","b":[1,2.5e1,-3],"c":{"d":true,"e":null},"f":false})");
        check(v && v->isObject(), "object parses");
        check(v && v->find("a") && v->find("a")->string() && *v->find("a")->string() == "x\"y\xC3\xA9\xF0\x9F\x98\x80",
              "escapes and surrogate pairs decode to UTF-8");
        check(v && v->find("c") && v->find("c")->find("d") && v->find("c")->find("d")->isBool(), "nested member");
        check(v && !v->find("zz"), "absent member");
        check(!parseJson("{\"a\":1,}"), "trailing comma refused");
        check(!parseJson("{\"a\":1} x"), "trailing text refused");
        check(!parseJson("{\"a\":\"\x01\"}"), "raw control character refused");
        check(!parseJson(std::string(100, '[') + std::string(100, ']')), "nesting limit");
        check(!parseJson("{\"a\":\"\\ud83d\"}"), "lone surrogate refused");
        check(parseJson("  [ ]  ") && parseJson("\"s\"") && parseJson("0") && !parseJson("01"), "scalars and leading zero rule");
        check(jsonQuote("a\"b\\c\n\x01") == "\"a\\\"b\\\\c\\n\\u0001\"", "quote escapes");
        check(utf8(L"\u00e9x") == "\xC3\xA9x" && wide("\xC3\xA9x") == L"\u00e9x", "UTF-8 conversions");
    }
    // --- QML preferences ------------------------------------------------------
    {
        const auto dir = std::filesystem::temp_directory_path() / ("veyra-headless-unit-" + std::to_string(GetCurrentProcessId()));
        std::filesystem::create_directories(dir);
        const auto file = dir / "qml-preferences.v1.json";
        check(!readQmlPreferences(file).readable, "missing file: defaults");
        { std::ofstream(file, std::ios::binary) << R"({"autoResume": true, "lastSource": {"kind": "capture", "label": "Cam Link 4K"}, "other": [1,2]})"; }
        const auto before = std::filesystem::last_write_time(file);
        auto p = readQmlPreferences(file);
        check(p.readable && p.autoResume && p.lastSourceKind == "capture" && p.lastSourceLabel == "Cam Link 4K", "lastSource and autoResume read");
        check(std::filesystem::last_write_time(file) == before, "file left untouched");
        { std::ofstream(file, std::ios::binary) << "{ damaged"; }
        p = readQmlPreferences(file);
        check(!p.readable && !p.autoResume && p.lastSourceKind.empty(), "damaged file: defaults");
        std::filesystem::remove_all(dir);
    }
    // --- request rules (no sockets) ---------------------------------------------
    {
        ControlServer server;
        std::string error;
        int calls = 0;
        std::string lastBody;
        check(server.start(0, kToken, [&](const HttpRequest& r) {
            ++calls;
            lastBody = r.body;
            if (r.path == "/status") return HttpResponse{200, R"({"state":"idle"})"};
            if (r.path == "/slow") { Sleep(2000); return HttpResponse{200, "{}"}; }
            return HttpResponse{404, R"({"error":"not_found"})"};
        }, error), "server starts on an ephemeral port");
        const auto port = server.port();
        check(port != 0, "port reported");
        const std::string host = "127.0.0.1:" + std::to_string(port);
        const std::string auth = "Bearer " + kToken;
        auto status = [&](const std::string& raw) { return server.handle(raw).status; };
        check(status(request("GET", "/status", host, auth)) == 200 && calls == 1, "valid request reaches the handler");
        check(status(request("GET", "/status", host, "Bearer " + kToken.substr(0, 31) + "X")) == 401, "wrong token 401");
        check(status(request("GET", "/status", host, "")) == 401, "missing token 401");
        check(status(request("GET", "/status", host, "Basic " + kToken)) == 401, "non-bearer 401");
        check(status(request("GET", "/status", host, auth + "0")) == 401, "longer token 401");
        check(status(request("GET", "/status", "localhost:" + std::to_string(port), auth)) == 403, "localhost Host 403");
        check(status(request("GET", "/status", "127.0.0.1:" + std::to_string(port + 1), auth)) == 403, "other port Host 403");
        check(status(request("GET", "/status", "evil.example", auth)) == 403, "foreign Host 403");
        check(status(request("GET", "/status", "evil.example", "Bearer nope-nope-nope-nope")) == 403, "Host is checked before the token");
        check(status(request("GET", "/status", host, auth, "Origin: https://evil.example\r\n")) == 403, "browser Origin 403");
        check(status(request("GET", "/status", host, auth, "Sec-Fetch-Mode: no-cors\r\n")) == 403, "Sec-Fetch 403");
        check(status("GARBAGE\r\n\r\n") == 400, "bad request line 400");
        check(status(request("GET", "/status", host, auth, "Host: 127.0.0.1:1\r\n")) == 400, "duplicate header 400");
        check(status(request("GET", "/status", host, auth, "Transfer-Encoding: chunked\r\n")) == 400, "chunked refused");
        check(status(request("POST", "/preset", host, auth, {}, R"({"name":"x"})")) == 404 && lastBody == R"({"name":"x"})", "POST body reaches the handler");
        check(status(request("POST", "/preset", host, auth, "Content-Type: text/plain\r\nContent-Length: 2\r\n", "") + "{}") == 415,
              "non-JSON body 415");
        check(status(request("POST", "/preset", host, auth, "Content-Length: 70000\r\nContent-Type: application/json\r\n")) == 413, "oversized body 413");
        const int before = calls;
        status(request("GET", "/status", host, "Bearer wrong-wrong-wrong-wrong"));
        check(calls == before, "rejected requests never reach the handler");
        const auto formatted = formatResponse(server.handle(request("GET", "/status", host, "Bearer wrong-wrong-wrong-wrong")));
        check(formatted.find(kToken) == std::string::npos && formatted.find("401 Unauthorized") != std::string::npos, "401 never echoes a token");

        // --- the same over real sockets --------------------------------------
        auto r = roundTrip(port, request("GET", "/status", host, auth));
        check(statusOf(r) == 200 && r.find(R"({"state":"idle"})") != std::string::npos &&
                  r.find("Connection: close") != std::string::npos,
              "socket: 200 with body");
        check(statusOf(roundTrip(port, request("GET", "/status", host, "Bearer " + std::string(32, 'z')))) == 401, "socket: wrong token 401");
        check(statusOf(roundTrip(port, request("GET", "/status", "127.0.0.2:" + std::to_string(port), auth))) == 403, "socket: wrong Host 403");
        // A body sent in a second packet still arrives.
        {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(port);
            inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
            connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
            const auto full = request("POST", "/preset", host, auth, {}, R"({"name":"split"})");
            const auto cut = full.size() - 6;
            send(s, full.data(), int(cut), 0);
            Sleep(150);
            send(s, full.data() + cut, int(full.size() - cut), 0);
            std::string out;
            char buf[1024];
            for (int n; (n = recv(s, buf, sizeof(buf), 0)) > 0;) out.append(buf, size_t(n));
            closesocket(s);
            check(statusOf(out) == 404 && lastBody == R"({"name":"split"})", "socket: body split across packets");
        }
        // A client that never finishes its headers neither delays other requests
        // nor outlives its 5 s; a slow handler does not block the server either.
        SOCKET stalled = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        {
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(port);
            inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
            connect(stalled, reinterpret_cast<sockaddr*>(&a), sizeof(a));
            send(stalled, "GET /status HTTP/1.1\r\n", 22, 0);
            std::string slow;
            std::thread slowClient([&] { slow = roundTrip(port, request("GET", "/slow", host, auth)); });
            Sleep(100);
            const auto t0 = std::chrono::steady_clock::now();
            const auto served = roundTrip(port, request("GET", "/status", host, auth));
            const double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            check(statusOf(served) == 200 && waited < 0.5,
                  "socket: a stalled client and a slow handler do not delay another request (" + std::to_string(waited) + " s)");
            slowClient.join();
            check(statusOf(slow) == 200, "socket: the slow handler still answers");
        }
        // The listener holds 127.0.0.1:<port> exclusively.
        {
            SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(port);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            const bool taken = bind(probe, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0;
            closesocket(probe);
            check(taken, "socket: the port is held on 127.0.0.1");
        }
        // stop() with the stalled client still connected: its connection is shut down,
        // so stop() returns at once instead of waiting out the 5 s request limit.
        const auto stopAt = std::chrono::steady_clock::now();
        const bool stopped = server.stop(std::chrono::milliseconds(1000));
        const double stopSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - stopAt).count();
        check(stopped && stopSeconds < 0.5, "stop with a stalled client connected returns at once (" + std::to_string(stopSeconds) + " s)");
        char probe = 0;
        check(recv(stalled, &probe, 1, 0) <= 0, "the stalled client's connection was closed by stop");
        closesocket(stalled);
        check(roundTrip(port, request("GET", "/status", host, auth)).empty(), "stopped server refuses connections");
    }
    std::cout << passed << " passed, " << failed << " failed\n";
    return failed ? 1 : 0;
}
