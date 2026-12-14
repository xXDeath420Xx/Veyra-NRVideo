// CertiFried build: see HeadlessControl.h.
#include "HeadlessControl.h"

#include <ws2tcpip.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <iterator>

namespace veyra::headless {
namespace {
constexpr size_t kMaxHeaderBytes = 8192;
constexpr size_t kMaxBodyBytes = 65536;
constexpr int kRequestSeconds = 5;
constexpr int kMaxJsonDepth = 64;

bool isHex(wchar_t c) { return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F'); }

template <class T>
bool parseUnsigned(std::wstring_view text, T maximum, T& out) {
    if (text.empty() || text.size() > 10) return false;
    uint64_t value = 0;
    for (wchar_t c : text) {
        if (c < L'0' || c > L'9') return false;
        value = value * 10 + uint64_t(c - L'0');
    }
    if (value > uint64_t(maximum)) return false;
    out = T(value);
    return true;
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; }
bool equalsNoCase(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return lower(x) == lower(y); });
}
std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}
bool validHeaderName(std::string_view name) {
    constexpr std::string_view punctuation = "!#$%&'*+-.^_`|~";
    return !name.empty() && std::all_of(name.begin(), name.end(), [&](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || punctuation.find(c) != std::string_view::npos;
    });
}
// Same length and same bytes, without an early exit on the first difference.
bool sameSecret(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    unsigned char difference = 0;
    for (size_t i = 0; i < a.size(); ++i) difference |= static_cast<unsigned char>(a[i] ^ b[i]);
    return difference == 0;
}

// --- JSON reader ------------------------------------------------------------
class JsonReader {
public:
    explicit JsonReader(std::string_view text) : s_(text) {}
    std::optional<JsonValue> document() {
        auto value = parseValue(0);
        skipSpace();
        if (!value || i_ != s_.size()) return std::nullopt;
        return value;
    }

private:
    std::string_view s_;
    size_t i_ = 0;
    void skipSpace() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) ++i_;
    }
    bool literal(std::string_view word) {
        if (s_.substr(i_, word.size()) != word) return false;
        i_ += word.size();
        return true;
    }
    std::optional<JsonValue> parseValue(int depth) {
        if (depth > kMaxJsonDepth) return std::nullopt;
        skipSpace();
        if (i_ >= s_.size()) return std::nullopt;
        const char c = s_[i_];
        JsonValue out;
        if (c == '{') {
            ++i_;
            auto object = std::make_shared<JsonObject>();
            skipSpace();
            if (i_ < s_.size() && s_[i_] == '}') { ++i_; out.v = object; return out; }
            for (;;) {
                skipSpace();
                auto key = parseString();
                if (!key) return std::nullopt;
                skipSpace();
                if (i_ >= s_.size() || s_[i_] != ':') return std::nullopt;
                ++i_;
                auto value = parseValue(depth + 1);
                if (!value) return std::nullopt;
                (*object)[std::move(*key)] = std::move(*value);
                skipSpace();
                if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
                if (i_ < s_.size() && s_[i_] == '}') { ++i_; break; }
                return std::nullopt;
            }
            out.v = object;
            return out;
        }
        if (c == '[') {
            ++i_;
            auto array = std::make_shared<JsonArray>();
            skipSpace();
            if (i_ < s_.size() && s_[i_] == ']') { ++i_; out.v = array; return out; }
            for (;;) {
                auto value = parseValue(depth + 1);
                if (!value) return std::nullopt;
                array->push_back(std::move(*value));
                skipSpace();
                if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
                if (i_ < s_.size() && s_[i_] == ']') { ++i_; break; }
                return std::nullopt;
            }
            out.v = array;
            return out;
        }
        if (c == '"') {
            auto text = parseString();
            if (!text) return std::nullopt;
            out.v = std::move(*text);
            return out;
        }
        if (literal("true")) { out.v = true; return out; }
        if (literal("false")) { out.v = false; return out; }
        if (literal("null")) { out.v = nullptr; return out; }
        return parseNumber();
    }
    std::optional<JsonValue> parseNumber() {
        const size_t start = i_;
        if (i_ < s_.size() && s_[i_] == '-') ++i_;
        if (i_ >= s_.size()) return std::nullopt;
        if (s_[i_] == '0') {
            ++i_;
        } else if (s_[i_] >= '1' && s_[i_] <= '9') {
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
        } else {
            return std::nullopt;
        }
        if (i_ < s_.size() && s_[i_] == '.') {
            ++i_;
            const size_t digits = i_;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
            if (i_ == digits) return std::nullopt;
        }
        if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
            ++i_;
            if (i_ < s_.size() && (s_[i_] == '+' || s_[i_] == '-')) ++i_;
            const size_t digits = i_;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
            if (i_ == digits) return std::nullopt;
        }
        double value = 0;
        const auto result = std::from_chars(s_.data() + start, s_.data() + i_, value);
        if (result.ec != std::errc{} || result.ptr != s_.data() + i_ || !std::isfinite(value)) return std::nullopt;
        JsonValue out;
        out.v = value;
        return out;
    }
    std::optional<unsigned> hex4() {
        if (i_ + 4 > s_.size()) return std::nullopt;
        unsigned value = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = s_[i_++];
            value <<= 4;
            if (c >= '0' && c <= '9') value |= unsigned(c - '0');
            else if (c >= 'a' && c <= 'f') value |= unsigned(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= unsigned(c - 'A' + 10);
            else return std::nullopt;
        }
        return value;
    }
    static void appendUtf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out += char(cp);
        } else if (cp < 0x800) {
            out += char(0xC0 | (cp >> 6));
            out += char(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += char(0xE0 | (cp >> 12));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        } else {
            out += char(0xF0 | (cp >> 18));
            out += char(0x80 | ((cp >> 12) & 0x3F));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        }
    }
    std::optional<std::string> parseString() {
        if (i_ >= s_.size() || s_[i_] != '"') return std::nullopt;
        ++i_;
        std::string out;
        while (i_ < s_.size()) {
            const char c = s_[i_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) return std::nullopt;
            if (c != '\\') { out += c; continue; }
            if (i_ >= s_.size()) return std::nullopt;
            const char e = s_[i_++];
            switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                auto unit = hex4();
                if (!unit) return std::nullopt;
                unsigned cp = *unit;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (i_ + 2 > s_.size() || s_[i_] != '\\' || s_[i_ + 1] != 'u') return std::nullopt;
                    i_ += 2;
                    auto low = hex4();
                    if (!low || *low < 0xDC00 || *low > 0xDFFF) return std::nullopt;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (*low - 0xDC00);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return std::nullopt;
                }
                appendUtf8(out, cp);
                break;
            }
            default: return std::nullopt;
            }
        }
        return std::nullopt;
    }
};

struct ParsedRequest {
    std::string method, path, version;
    std::map<std::string, std::string, std::less<>> headers; // lower-case names
    std::string_view body;
    size_t headerEnd = 0;
};
// 0 on success, otherwise the HTTP status to answer with.
int parseRequest(std::string_view raw, ParsedRequest& out) {
    const auto end = raw.find("\r\n\r\n");
    if (end == std::string_view::npos || end > kMaxHeaderBytes) return 400;
    out.headerEnd = end + 4;
    std::string_view head = raw.substr(0, end);
    const auto firstEnd = head.find("\r\n");
    const std::string_view line = head.substr(0, firstEnd);
    const auto a = line.find(' ');
    const auto b = a == std::string_view::npos ? a : line.find(' ', a + 1);
    if (a == std::string_view::npos || b == std::string_view::npos || line.find(' ', b + 1) != std::string_view::npos) return 400;
    out.method = std::string(line.substr(0, a));
    out.path = std::string(line.substr(a + 1, b - a - 1));
    out.version = std::string(line.substr(b + 1));
    if (out.method.empty() || out.path.empty() || out.path[0] != '/' || (out.version != "HTTP/1.1" && out.version != "HTTP/1.0"))
        return 400;
    std::string_view rest = firstEnd == std::string_view::npos ? std::string_view{} : head.substr(firstEnd + 2);
    while (!rest.empty()) {
        const auto next = rest.find("\r\n");
        const std::string_view h = rest.substr(0, next);
        rest = next == std::string_view::npos ? std::string_view{} : rest.substr(next + 2);
        if (h.empty() || h.front() == ' ' || h.front() == '\t') return 400; // no obsolete line folding
        const auto colon = h.find(':');
        if (colon == std::string_view::npos) return 400;
        std::string name(h.substr(0, colon));
        std::transform(name.begin(), name.end(), name.begin(), lower);
        if (!validHeaderName(name)) return 400;
        if (!out.headers.emplace(std::move(name), std::string(trim(h.substr(colon + 1)))).second) return 400;
    }
    out.body = raw.substr(out.headerEnd);
    return 0;
}

HttpResponse error(int status, std::string_view code) {
    return {status, "{\"ok\":false,\"error\":" + jsonQuote(code) + "}"};
}

// Content-Length from the raw headers, before the request is otherwise checked:
// the socket reader needs it to know how much to read. -1: absent or invalid.
long long declaredLength(std::string_view head) {
    size_t at = 0;
    while ((at = head.find("\r\n", at)) != std::string_view::npos) {
        at += 2;
        const auto lineEnd = head.find("\r\n", at);
        const auto line = head.substr(at, lineEnd == std::string_view::npos ? std::string_view::npos : lineEnd - at);
        const auto colon = line.find(':');
        if (colon != std::string_view::npos && equalsNoCase(trim(line.substr(0, colon)), "content-length")) {
            const auto value = trim(line.substr(colon + 1));
            long long n = 0;
            const auto r = std::from_chars(value.data(), value.data() + value.size(), n);
            return r.ec == std::errc{} && r.ptr == value.data() + value.size() && n >= 0 ? n : -1;
        }
    }
    return 0;
}

bool sendAll(SOCKET s, std::string_view data) {
    while (!data.empty()) {
        const int n = send(s, data.data(), int(std::min<size_t>(data.size(), 1 << 20)), 0);
        if (n <= 0) return false;
        data.remove_prefix(size_t(n));
    }
    return true;
}
} // namespace

// --- command line -------------------------------------------------------------
bool validSession(std::wstring_view session) {
    return session.size() == 16 && std::all_of(session.begin(), session.end(), isHex);
}

// CON, PRN, AUX, NUL, COM1-9, LPT1-9, with or without an extension: Windows devices, not folders.
static bool reservedDeviceName(std::wstring_view part) {
    std::wstring stem(part.substr(0, part.find(L'.')));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back();
    for (auto& c : stem) c = wchar_t(towupper(c));
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL") return true;
    return stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) && stem[3] >= L'1' && stem[3] <= L'9';
}

bool validRuntimeRoot(std::wstring_view path) {
    if (path.size() < 3 || path.size() > 1024) return false;
    const wchar_t drive = path[0];
    if (!((drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z')) || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/'))
        return false;
    std::wstring_view rest = path.substr(3);
    bool named = false; // a drive root alone is not a Veyra folder
    while (!rest.empty()) {
        const auto end = rest.find_first_of(L"\\/");
        const auto part = rest.substr(0, end);
        rest = end == std::wstring_view::npos ? std::wstring_view{} : rest.substr(end + 1);
        if (part.empty()) {
            if (rest.empty()) break; // one trailing separator
            return false;            // "\\" inside the path
        }
        if (part == L"." || part == L".." || part.back() == L'.' || part.back() == L' ') return false;
        if (reservedDeviceName(part)) return false;
        named = true;
        for (const wchar_t c : part)
            if (c < 0x20 || c == L':' || c == L'*' || c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') return false;
    }
    return named;
}

std::filesystem::path withoutTrailingSeparators(std::filesystem::path path) {
    while (!path.has_filename() && path.has_relative_path()) path = path.parent_path();
    return path;
}

bool pathInside(const std::filesystem::path& child, const std::filesystem::path& parent) {
    // Resolved as Windows resolves them (junctions, 8.3 names), compared without case.
    const auto resolve = [](const std::filesystem::path& p) {
        std::error_code ec;
        auto r = std::filesystem::weakly_canonical(p, ec);
        if (ec) r = std::filesystem::absolute(p, ec).lexically_normal();
        return withoutTrailingSeparators(r.make_preferred());
    };
    const auto c = resolve(child), p = resolve(parent);
    const auto upper = [](const std::filesystem::path& part) {
        auto s = part.wstring();
        for (auto& ch : s) ch = wchar_t(towupper(ch));
        return s;
    };
    auto ci = c.begin();
    for (auto pi = p.begin(); pi != p.end(); ++pi, ++ci)
        if (ci == c.end() || upper(*pi) != upper(*ci)) return false;
    return true;
}

bool parseArguments(std::span<const std::wstring> args, Arguments& out, std::string& error) {
    out = {};
    bool session = false, port = false, dataDir = false, parent = false, runtimeRoot = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const auto& name = args[i];
        if (i + 1 >= args.size()) { error = "missing value for " + utf8(name); return false; }
        const auto& value = args[++i];
        if (name == L"--session") {
            if (session || !validSession(value)) { error = "--session needs 16 hex digits"; return false; }
            out.session = value;
            session = true;
        } else if (name == L"--control-port") {
            if (port || !parseUnsigned<uint16_t>(value, 65535, out.controlPort)) { error = "--control-port needs 0..65535"; return false; }
            port = true;
        } else if (name == L"--data-dir") {
            if (dataDir || value.empty()) { error = "--data-dir needs a folder"; return false; }
            out.dataDir = value;
            dataDir = true;
        } else if (name == L"--parent-pid") {
            if (parent || !parseUnsigned<DWORD>(value, 0xFFFFFFFFu, out.parentPid) || out.parentPid == 0) {
                error = "--parent-pid needs a process id";
                return false;
            }
            parent = true;
        } else if (name == L"--runtime-root") {
            if (runtimeRoot || !validRuntimeRoot(value)) { error = "--runtime-root needs a local absolute folder (X:\\...)"; return false; }
            // No trailing separator: Veyra's managed-install lookup reads the folder's own name.
            out.runtimeRoot = withoutTrailingSeparators(std::filesystem::path(value).lexically_normal().make_preferred());
            runtimeRoot = true;
        } else {
            error = "unknown option " + utf8(name);
            return false;
        }
    }
    if (!session) { error = "--session is required"; return false; }
    if (!port) { error = "--control-port is required"; return false; }
    // Nothing is ever written under the Veyra install's version folder: the profile (and
    // headless.log in it) must be named, and must be somewhere else.
    if (runtimeRoot && !dataDir) { error = "--runtime-root needs --data-dir (the Veyra profile folder)"; return false; }
    if (runtimeRoot && pathInside(out.dataDir, out.runtimeRoot)) { error = "--data-dir must not be inside --runtime-root"; return false; }
    return true;
}

// --- vendor runtimes ------------------------------------------------------------
VendorRuntimes findVendorRuntimes(const std::filesystem::path& runtimeDir, const std::filesystem::path& dataDir) {
    const auto file = [](const std::filesystem::path& p) {
        std::error_code ec;
        return std::filesystem::is_regular_file(p, ec);
    };
    VendorRuntimes found;
    if (!runtimeDir.empty() && file(runtimeDir.parent_path() / L"config" / L"ngx-local.json")) {
        for (const auto* dll : {L"nvngx_vsr.dll", L"nvngx_dlss.dll", L"nvngx_dlssg.dll", L"nvngx_truehdr.dll",
                                L"nr-ampere\\nvngx_dlssnr.dll", L"nr-original\\nvngx_dlssnr.dll"})
            if (file(runtimeDir / dll)) found.nvidia = true;
    }
    if (!dataDir.empty()) {
        found.amd = file(dataDir / L"amd" / L"fidelityfx" / L"amd_fidelityfx_loader_dx12.dll");
        found.intel = file(dataDir / L"intel" / L"experimental" / L"libxess.dll") ||
                      file(dataDir / L"intel" / L"experimental" / L"libxess_fg.dll");
    }
    return found;
}

std::string missingRuntimeNames(const VendorRuntimes& found) {
    std::string out;
    const auto add = [&](bool present, const char* name) {
        if (!present) out += (out.empty() ? "" : ", ") + std::string(name);
    };
    add(found.nvidia, "NVIDIA");
    add(found.amd, "AMD");
    add(found.intel, "Intel");
    return out;
}

// --- token ------------------------------------------------------------------
bool validToken(std::string_view token) {
    constexpr std::string_view extra = "-_.~+/=";
    return token.size() >= 16 && token.size() <= 256 && std::all_of(token.begin(), token.end(), [&](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || extra.find(c) != std::string_view::npos;
    });
}

std::optional<std::string> readTokenLine(HANDLE input) {
    if (!input || input == INVALID_HANDLE_VALUE) return std::nullopt;
    std::string line;
    char c = 0;
    DWORD read = 0;
    // One byte at a time: nothing after the line is consumed, and the line is short.
    while (line.size() <= 258 && ReadFile(input, &c, 1, &read, nullptr) && read == 1) {
        if (c == '\n') break;
        line += c;
    }
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (!validToken(line)) {
        SecureZeroMemory(line.data(), line.size());
        return std::nullopt;
    }
    return line;
}

// --- JSON -------------------------------------------------------------------
const JsonValue* JsonValue::find(std::string_view key) const {
    const auto* o = object();
    if (!o) return nullptr;
    const auto it = o->find(key);
    return it == o->end() ? nullptr : &it->second;
}

std::optional<JsonValue> parseJson(std::string_view text) { return JsonReader(text).document(); }

std::string jsonQuote(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                constexpr char digits[] = "0123456789abcdef";
                out += "\\u00";
                out += digits[(c >> 4) & 0xF];
                out += digits[c & 0xF];
            } else {
                out += c;
            }
        }
    }
    return out + "\"";
}

std::string utf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? size_t(n) : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}
std::wstring wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring out(n > 0 ? size_t(n) : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n);
    return out;
}

// --- QML preferences -----------------------------------------------------------
QmlPreferences readQmlPreferences(const std::filesystem::path& file) {
    QmlPreferences out;
    std::ifstream in(file, std::ios::binary);
    if (!in) return out;
    std::string text;
    text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (text.size() > (8u << 20)) return out;
    if (text.size() >= 3 && text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);
    const auto doc = parseJson(text);
    if (!doc || !doc->isObject()) return out;
    out.readable = true;
    if (const auto* resume = doc->find("autoResume"); resume && resume->isBool()) out.autoResume = std::get<bool>(resume->v);
    if (const auto* last = doc->find("lastSource"); last && last->isObject()) {
        if (const auto* kind = last->find("kind"); kind && kind->string()) out.lastSourceKind = *kind->string();
        if (const auto* label = last->find("label"); label && label->string()) out.lastSourceLabel = *label->string();
    }
    return out;
}

// --- control server --------------------------------------------------------------
const char* httpReason(int status) {
    switch (status) {
    case 200: return "OK";
    case 202: return "Accepted";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 413: return "Content Too Large";
    case 415: return "Unsupported Media Type";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

std::string formatResponse(const HttpResponse& r) {
    std::string out = "HTTP/1.1 " + std::to_string(r.status) + " " + httpReason(r.status) + "\r\n";
    out += "Content-Type: application/json; charset=utf-8\r\n";
    out += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
    out += "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    return out + r.body;
}

ControlServer::ControlServer() : stopEvent_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
ControlServer::~ControlServer() {
    // A handler that never returns would use this object after it is gone.
    if (!stop(std::chrono::seconds(30))) std::abort();
    if (stopEvent_) CloseHandle(stopEvent_);
}

bool ControlServer::start(uint16_t port, std::string token, HttpHandler handler, std::string& errorText) {
    if (listener_ != INVALID_SOCKET || acceptThread_.joinable()) { errorText = "already listening"; return false; }
    if (!validToken(token)) { errorText = "invalid token"; return false; }
    if (!stopEvent_) { errorText = "event creation failed"; return false; }
    ResetEvent(stopEvent_);
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) { errorText = "WSAStartup failed"; return false; }
    wsa_ = true;
    const SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) { errorText = "socket failed " + std::to_string(WSAGetLastError()); stop(); return false; }
    listener_ = listener;
    BOOL exclusive = TRUE;
    setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // 127.0.0.1 only
    if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || listen(listener, 16) != 0) {
        errorText = "cannot listen on 127.0.0.1:" + std::to_string(port) + " (" + std::to_string(WSAGetLastError()) + ")";
        stop();
        return false;
    }
    int length = sizeof(address);
    getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
    port_ = ntohs(address.sin_port);
    token_ = std::move(token);
    handler_ = std::move(handler);
    stopping_ = false;
    {
        std::lock_guard lock(mutex_);
        accepting_ = true;
    }
    acceptThread_ = std::thread([this] { acceptLoop(); });
    return true;
}

bool ControlServer::stop(std::chrono::milliseconds timeout) {
    stopping_ = true;
    if (const SOCKET listener = listener_.exchange(INVALID_SOCKET); listener != INVALID_SOCKET) closesocket(listener); // wakes accept()
    if (stopEvent_) SetEvent(stopEvent_); // wakes every connection wait; each closes its own socket
    std::unique_lock lock(mutex_);
    const bool done = changed_.wait_for(lock, timeout, [this] { return !accepting_ && workers_ == 0; });
    lock.unlock();
    if (!done) return false;
    if (acceptThread_.joinable()) acceptThread_.join();
    if (wsa_) {
        WSACleanup();
        wsa_ = false;
    }
    if (!token_.empty()) SecureZeroMemory(token_.data(), token_.size());
    token_.clear();
    return true;
}

void ControlServer::acceptLoop() {
    for (;;) {
        const SOCKET listener = listener_;
        const SOCKET client = listener == INVALID_SOCKET ? INVALID_SOCKET : accept(listener, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            if (stopping_ || listener_ == INVALID_SOCKET) break;
            Sleep(10);
            continue;
        }
        std::unique_lock lock(mutex_);
        if (stopping_ || workers_ >= kMaxConnections) {
            lock.unlock();
            if (!stopping_) sendAll(client, formatResponse(error(503, "too many connections")));
            shutdown(client, SD_BOTH);
            closesocket(client);
            continue;
        }
        ++workers_;
        lock.unlock();
        try {
            std::thread([this, client] { serve(client); }).detach();
        } catch (...) {
            lock.lock();
            --workers_;
            lock.unlock();
            closesocket(client);
        }
    }
    std::lock_guard lock(mutex_);
    accepting_ = false;
    changed_.notify_all();
}

void ControlServer::serve(SOCKET client) {
    // One request per connection, bounded in size and in time. The wait also
    // ends when stop() sets stopEvent_ (select() would not wake for that).
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kRequestSeconds);
    const WSAEVENT readable = WSACreateEvent();
    std::string raw;
    bool complete = false, timedOut = false;
    size_t need = 0;
    char buffer[4096];
    if (readable != WSA_INVALID_EVENT && WSAEventSelect(client, readable, FD_READ | FD_CLOSE) == 0) {
        for (;;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) { timedOut = true; break; }
            const HANDLE waits[2] = {readable, stopEvent_};
            const DWORD woke = WSAWaitForMultipleEvents(2, waits, FALSE, DWORD(left), FALSE);
            if (woke == WSA_WAIT_TIMEOUT) { timedOut = true; break; }
            if (woke != WSA_WAIT_EVENT_0) break; // stopping, or a failed wait
            WSAResetEvent(readable);
            const int n = recv(client, buffer, sizeof(buffer), 0);
            if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) continue;
            if (n <= 0) break;
            raw.append(buffer, size_t(n));
            if (!need) {
                const auto end = raw.find("\r\n\r\n");
                if (end == std::string::npos) {
                    if (raw.size() > kMaxHeaderBytes) { complete = true; break; } // answered 400 by handle()
                    continue;
                }
                const auto length = declaredLength(std::string_view(raw).substr(0, end));
                // Oversized or invalid lengths are answered without reading the body.
                if (length < 0 || size_t(length) > kMaxBodyBytes) { complete = true; break; }
                need = end + 4 + size_t(length);
            }
            if (raw.size() >= need) { complete = true; break; }
        }
        // Back to a blocking socket for the reply.
        WSAEventSelect(client, nullptr, 0);
        u_long blocking = 0;
        ioctlsocket(client, FIONBIO, &blocking);
    }
    if (readable != WSA_INVALID_EVENT) WSACloseEvent(readable);
    if (!stopping_) {
        if (complete || (!raw.empty() && !timedOut)) {
            if (raw.size() > kMaxHeaderBytes + kMaxBodyBytes + 4) raw.resize(kMaxHeaderBytes + kMaxBodyBytes + 4);
            const auto response = complete ? handle(raw) : error(400, "incomplete request");
            sendAll(client, formatResponse(response));
        } else if (timedOut && !raw.empty()) {
            sendAll(client, formatResponse(error(408, "request timeout")));
        }
    }
    shutdown(client, SD_BOTH);
    closesocket(client);
    std::lock_guard lock(mutex_);
    --workers_;
    changed_.notify_all();
}

HttpResponse ControlServer::handle(std::string_view raw) const {
    ParsedRequest request;
    if (const int status = parseRequest(raw, request)) return error(status, "invalid request");
    const auto& h = request.headers;
    if (h.contains("transfer-encoding")) return error(400, "invalid request framing");
    // Host first: a request through another name (DNS rebinding) learns nothing, not even 401.
    const auto host = h.find("host");
    if (host == h.end() || !equalsNoCase(host->second, "127.0.0.1:" + std::to_string(port_))) return error(403, "untrusted host");
    // Native clients only: browsers always add Origin or Sec-Fetch-* to cross-site requests.
    if (h.contains("origin") || h.contains("sec-fetch-site") || h.contains("sec-fetch-mode") || h.contains("sec-fetch-dest") ||
        h.contains("sec-fetch-user"))
        return error(403, "native clients only");
    const auto authorization = h.find("authorization");
    constexpr std::string_view prefix = "Bearer ";
    if (authorization == h.end() || token_.empty() || authorization->second.size() <= prefix.size() ||
        !equalsNoCase(std::string_view(authorization->second).substr(0, prefix.size()), prefix) ||
        !sameSecret(std::string_view(authorization->second).substr(prefix.size()), token_))
        return error(401, "unauthorized");
    long long length = 0;
    if (const auto cl = h.find("content-length"); cl != h.end()) {
        const auto& value = cl->second;
        const auto r = std::from_chars(value.data(), value.data() + value.size(), length);
        if (r.ec != std::errc{} || r.ptr != value.data() + value.size() || length < 0) return error(400, "invalid content length");
    }
    if (size_t(length) > kMaxBodyBytes) return error(413, "body too large");
    if (request.body.size() < size_t(length)) return error(400, "incomplete body");
    HttpRequest out{request.method, request.path, std::string(request.body.substr(0, size_t(length)))};
    if (!out.body.empty()) {
        const auto type = h.find("content-type");
        std::string mime = type == h.end() ? std::string{} : type->second.substr(0, type->second.find(';'));
        if (!equalsNoCase(trim(mime), "application/json")) return error(415, "expected application/json");
    }
    if (out.method != "GET" && out.method != "POST") return error(405, "method not allowed");
    try {
        return handler_ ? handler_(out) : error(404, "not_found");
    } catch (...) {
        return error(500, "internal error");
    }
}

} // namespace veyra::headless
