// Linux host backend, area "http": the system HTTP stack over libcurl (with OpenSSL), the proxy
// settings from the environment.
//
// - A Session shares a connection cache and DNS cache (CURLSH) between its requests; HTTP/2 over
//   TLS when the server offers it; responses are decompressed. TLS sessions are not resumed, so a
//   new connection always carries the server's chain.
// - A Request drives one libcurl easy handle on its own multi handle: send() runs the transfer
//   until the response head is complete, read() until more body bytes arrive, and cancel() wakes
//   whichever is waiting. timeout_ms bounds connecting and each wait for the server.
// - Server certificates: libcurl checks neither the chain nor the host name. The Trust callback
//   runs for every request once its connection is ready (new or reused) and before any request
//   byte is written (CURLOPT_PREREQFUNCTION), with the chain of that connection's TLS session
//   (CURLINFO_TLS_SSL_PTR); a refusal ends the request there.
// - Redirects are not followed, there is no cookie engine, and credentials go out only after
//   set_credentials.
// - user_proxy() reports the environment's proxies (http_proxy, https_proxy, all_proxy, no_proxy)
//   and GNOME GSettings auto-configuration (org.gnome.system.proxy) when configured.
// - auto_proxy() resolves the PAC URL (explicit or GSettings org.gnome.system.proxy autoconfig-url),
//   fetches the script directly over libcurl (honouring timeout_ms and ALCHEMY_NETWORK policy), and
//   evaluates FindProxyForURL(url, host) with an embedded PAC JavaScript-subset interpreter.
#include "alchemy/host/http.hpp"
#include "alchemy/host/network_policy.hpp"

#include <arpa/inet.h>
#include <curl/curl.h>
#include <dlfcn.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace alchemy::host::http {
namespace {

void global_init() {
    static const bool ready = [] { return curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK; }();
    static_cast<void>(ready);
}

Error error_of(const Failure& failure) {
    switch (failure.kind) {
    case Failure::Kind::none: return Error::none;
    case Failure::Kind::cancelled: return Error::interrupted;
    case Failure::Kind::trust_rejected: return Error::access_denied;
    case Failure::Kind::timed_out: return Error::timed_out;
    case Failure::Kind::name_not_resolved: return Error::host_unreachable;
    case Failure::Kind::cannot_connect: return Error::connection_refused;
    case Failure::Kind::connection_lost: return Error::connection_reset;
    case Failure::Kind::secure_channel: return Error::protocol_not_supported;
    case Failure::Kind::client_certificate_required: return Error::permission;
    case Failure::Kind::bad_response: return Error::io;
    case Failure::Kind::bad_url: return Error::invalid_argument;
    case Failure::Kind::unsupported_scheme: return Error::protocol_not_supported;
    case Failure::Kind::other: return Error::other;
    }
    return Error::other;
}

Failure failure_of(CURLcode code) {
    Failure failure;
    switch (code) {
    case CURLE_OK: break;
    case CURLE_COULDNT_RESOLVE_HOST: case CURLE_COULDNT_RESOLVE_PROXY: failure.kind = Failure::Kind::name_not_resolved; break;
    case CURLE_COULDNT_CONNECT: failure.kind = Failure::Kind::cannot_connect; break;
    case CURLE_OPERATION_TIMEDOUT: failure.kind = Failure::Kind::timed_out; break;
    case CURLE_SSL_CONNECT_ERROR: case CURLE_PEER_FAILED_VERIFICATION: case CURLE_SSL_CIPHER: case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_ENGINE_NOTFOUND: case CURLE_SSL_ENGINE_SETFAILED: case CURLE_SSL_ISSUER_ERROR: case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
        failure.kind = Failure::Kind::secure_channel; break;
    case CURLE_SSL_CLIENTCERT: failure.kind = Failure::Kind::client_certificate_required; break;
    case CURLE_SEND_ERROR: case CURLE_RECV_ERROR: case CURLE_GOT_NOTHING: case CURLE_PARTIAL_FILE: case CURLE_HTTP2: case CURLE_HTTP2_STREAM:
        failure.kind = Failure::Kind::connection_lost; break;
    case CURLE_WEIRD_SERVER_REPLY: case CURLE_BAD_CONTENT_ENCODING: failure.kind = Failure::Kind::bad_response; break;
    case CURLE_URL_MALFORMAT: failure.kind = Failure::Kind::bad_url; break;
    case CURLE_UNSUPPORTED_PROTOCOL: failure.kind = Failure::Kind::unsupported_scheme; break;
    case CURLE_ABORTED_BY_CALLBACK: failure.kind = Failure::Kind::cancelled; break;
    default:
        failure.kind = Failure::Kind::other;
        failure.detail = std::string("libcurl: ") + curl_easy_strerror(code);
        break;
    }
    return failure;
}

std::string lowered(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return text;
}
std::string trimmed(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n");
    return std::string(text.substr(first, last - first + 1));
}

// One proxy-list entry for `scheme` ("[scheme=]host[:port]"; an entry without a scheme serves every scheme).
std::string proxy_for(std::string_view list, std::string_view scheme) {
    std::string fallback;
    std::size_t at = 0;
    while (at < list.size()) {
        const auto end = std::min(list.find_first_of("; \t", at), list.size());
        const auto entry = trimmed(list.substr(at, end - at));
        at = end + 1;
        if (entry.empty()) continue;
        const auto equals = entry.find('=');
        if (equals == std::string::npos) { if (fallback.empty()) fallback = entry; continue; }
        if (lowered(entry.substr(0, equals)) == scheme) return entry.substr(equals + 1);
    }
    return fallback;
}

// The environment's proxy URL for one variable pair, as "host:port".
std::string environment_proxy(const char* lower, const char* upper) {
    const char* value = std::getenv(lower);
    if (!value || !*value) value = std::getenv(upper);
    if (!value || !*value) return {};
    std::string text = value;
    if (const auto scheme = text.find("://"); scheme != std::string::npos) text.erase(0, scheme + 3);
    if (const auto credentials = text.rfind('@'); credentials != std::string::npos) text.erase(0, credentials + 1);
    while (!text.empty() && text.back() == '/') text.pop_back();
    return text;
}

// A session's shared caches, locked per data kind (libcurl's share interface).
struct SessionState {
    std::string agent;
    Proxy proxy;
    CURLSH* share{};
    std::array<std::mutex, CURL_LOCK_DATA_LAST> locks;

    static void lock(CURL*, curl_lock_data data, curl_lock_access, void* self) {
        static_cast<SessionState*>(self)->locks[static_cast<std::size_t>(data)].lock();
    }
    static void unlock(CURL*, curl_lock_data data, void* self) {
        static_cast<SessionState*>(self)->locks[static_cast<std::size_t>(data)].unlock();
    }
    ~SessionState() { if (share) curl_share_cleanup(share); }
};

// ---- GSettings proxy lookup (libgio-2.0.so.0 via dlopen) ------------------------------------

struct GioSettingsApi {
    using Source = void;
    using Schema = void;
    using Object = void;
    Source* (*schema_source_default)() = nullptr;
    Schema* (*schema_lookup)(Source*, const char*, int) = nullptr;
    int (*schema_has_key)(Schema*, const char*) = nullptr;
    void (*schema_unref)(Schema*) = nullptr;
    Object* (*settings_new)(const char*) = nullptr;
    char* (*get_string)(Object*, const char*) = nullptr;
    void (*free_mem)(void*) = nullptr;
    void (*object_unref)(Object*) = nullptr;
};

const GioSettingsApi* gio_settings_api() {
    static const GioSettingsApi* const api = []() -> const GioSettingsApi* {
        void* library = dlopen("libgio-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!library) return nullptr;
        auto* loaded = new GioSettingsApi();
        const auto bind = [&](auto& slot, const char* name) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(dlsym(library, name));
            return slot != nullptr;
        };
        if (!bind(loaded->schema_source_default, "g_settings_schema_source_get_default") ||
            !bind(loaded->schema_lookup, "g_settings_schema_source_lookup") ||
            !bind(loaded->schema_has_key, "g_settings_schema_has_key") ||
            !bind(loaded->schema_unref, "g_settings_schema_unref") ||
            !bind(loaded->settings_new, "g_settings_new") ||
            !bind(loaded->get_string, "g_settings_get_string") ||
            !bind(loaded->free_mem, "g_free") ||
            !bind(loaded->object_unref, "g_object_unref")) {
            delete loaded;
            return nullptr;
        }
        return loaded;
    }();
    return api;
}

struct GSettingsProxy {
    std::string mode;
    std::string autoconfig_url;
};

std::optional<GSettingsProxy> read_gsettings_proxy() {
    const auto* g = gio_settings_api();
    if (!g) return std::nullopt;
    auto* source = g->schema_source_default();
    auto* schema = source ? g->schema_lookup(source, "org.gnome.system.proxy", 1) : nullptr;
    if (!schema) return std::nullopt;
    const bool has_mode = g->schema_has_key(schema, "mode") != 0;
    const bool has_url = g->schema_has_key(schema, "autoconfig-url") != 0;
    g->schema_unref(schema);
    if (!has_mode) return std::nullopt;
    auto* settings = g->settings_new("org.gnome.system.proxy");
    if (!settings) return std::nullopt;
    GSettingsProxy out;
    if (char* m = g->get_string(settings, "mode")) {
        out.mode = lowered(trimmed(m));
        g->free_mem(m);
    }
    if (has_url) {
        if (char* u = g->get_string(settings, "autoconfig-url")) {
            out.autoconfig_url = trimmed(u);
            g->free_mem(u);
        }
    }
    g->object_unref(settings);
    return out;
}

// ---- PAC helpers & embedded JavaScript-subset evaluator -------------------------------------

std::string uppered(std::string_view text) {
    std::string out(text);
    for (auto& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

std::string extract_url_host(std::string_view url) {
    const auto scheme = url.find("://");
    if (scheme == std::string_view::npos || scheme == 0) return {};
    auto rest = url.substr(scheme + 3);
    rest = rest.substr(0, rest.find_first_of("/?#"));
    if (const auto at = rest.rfind('@'); at != std::string_view::npos) rest = rest.substr(at + 1);
    if (rest.empty()) return {};
    if (rest.front() == '[') {
        const auto close = rest.find(']');
        if (close == std::string_view::npos || close <= 1) return {};
        return lowered(std::string(rest.substr(1, close - 1)));
    }
    const auto host = rest.substr(0, rest.find(':'));
    if (host.empty()) return {};
    return lowered(std::string(host));
}

bool has_http_scheme(std::string_view url) {
    const auto sep = url.find("://");
    if (sep == std::string_view::npos) return false;
    const auto scheme = lowered(std::string(url.substr(0, sep)));
    return scheme == "http" || scheme == "https";
}

bool parse_ipv4(std::string_view text, std::uint32_t& out_host_order) {
    std::string copy(text);
    in_addr addr{};
    if (inet_pton(AF_INET, copy.c_str(), &addr) != 1) return false;
    out_host_order = ntohl(addr.s_addr);
    return true;
}

bool sh_exp_match(std::string_view str, std::string_view pat) {
    std::size_t s = 0, p = 0, star = std::string_view::npos, match = 0;
    while (s < str.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == str[s])) {
            ++s;
            ++p;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            match = s;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            s = ++match;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

std::string pac_dns_resolve(std::string_view host) {
    if (host.empty()) return {};
    std::uint32_t literal{};
    if (parse_ipv4(host, literal)) return std::string(host);
    if (network_policy::loopback_only() && !network_policy::loopback_host(host) && !network_policy::numeric_host(host))
        return {};
    if (network_policy::listed_host(host)) return {};
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* list = nullptr;
    const std::string query(host);
    if (getaddrinfo(query.c_str(), nullptr, &hints, &list) != 0 || !list) return {};
    char buf[INET_ADDRSTRLEN]{};
    const char* text = inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(list->ai_addr)->sin_addr, buf, sizeof(buf));
    std::string result = text ? text : "";
    freeaddrinfo(list);
    return result;
}

std::string pac_my_ip_address() {
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0 || !list) return "127.0.0.1";
    std::string fallback = "127.0.0.1";
    std::string chosen;
    for (auto* it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        if (!(it->ifa_flags & IFF_UP)) continue;
        char buf[INET_ADDRSTRLEN]{};
        const char* text = inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(it->ifa_addr)->sin_addr, buf, sizeof(buf));
        if (!text) continue;
        if (it->ifa_flags & IFF_LOOPBACK) {
            fallback = text;
        } else {
            chosen = text;
            break;
        }
    }
    freeifaddrs(list);
    return chosen.empty() ? fallback : chosen;
}

namespace pac {

struct Value {
    enum class Kind : std::uint8_t { undefined, null_v, boolean, number, string, array } kind{Kind::undefined};
    bool b{};
    double n{};
    std::string s;
    std::shared_ptr<std::vector<Value>> arr;

    static Value undef() { return {}; }
    static Value null_val() { Value v; v.kind = Kind::null_v; return v; }
    static Value make_bool(bool x) { Value v; v.kind = Kind::boolean; v.b = x; return v; }
    static Value make_num(double x) { Value v; v.kind = Kind::number; v.n = x; return v; }
    static Value make_str(std::string x) { Value v; v.kind = Kind::string; v.s = std::move(x); return v; }
    static Value make_arr(std::vector<Value> elems = {}) {
        Value v;
        v.kind = Kind::array;
        v.arr = std::make_shared<std::vector<Value>>(std::move(elems));
        return v;
    }

    bool to_bool() const {
        switch (kind) {
        case Kind::undefined:
        case Kind::null_v: return false;
        case Kind::boolean: return b;
        case Kind::number: return n != 0.0 && !std::isnan(n);
        case Kind::string: return !s.empty();
        case Kind::array: return true;
        }
        return false;
    }

    double to_num() const {
        switch (kind) {
        case Kind::undefined: return std::numeric_limits<double>::quiet_NaN();
        case Kind::null_v: return 0.0;
        case Kind::boolean: return b ? 1.0 : 0.0;
        case Kind::number: return n;
        case Kind::string: {
            const auto t = trimmed(s);
            if (t.empty()) return 0.0;
            char* end = nullptr;
            const double val = std::strtod(t.c_str(), &end);
            return end && *end == '\0' ? val : std::numeric_limits<double>::quiet_NaN();
        }
        case Kind::array: return std::numeric_limits<double>::quiet_NaN();
        }
        return 0.0;
    }

    std::string to_str() const {
        switch (kind) {
        case Kind::undefined: return "undefined";
        case Kind::null_v: return "null";
        case Kind::boolean: return b ? "true" : "false";
        case Kind::number: {
            if (std::isnan(n)) return "NaN";
            if (std::isinf(n)) return n < 0 ? "-Infinity" : "Infinity";
            if (n == std::trunc(n) && std::abs(n) < 1e15)
                return std::to_string(static_cast<std::int64_t>(n));
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.15g", n);
            return buf;
        }
        case Kind::string: return s;
        case Kind::array: {
            std::string out;
            if (arr) {
                for (std::size_t i = 0; i < arr->size(); ++i) {
                    if (i) out += ',';
                    if ((*arr)[i].kind != Kind::undefined && (*arr)[i].kind != Kind::null_v) out += (*arr)[i].to_str();
                }
            }
            return out;
        }
        }
        return {};
    }
};

bool strict_eq(const Value& a, const Value& b) {
    if (a.kind != b.kind) return false;
    switch (a.kind) {
    case Value::Kind::undefined:
    case Value::Kind::null_v: return true;
    case Value::Kind::boolean: return a.b == b.b;
    case Value::Kind::number: return a.n == b.n;
    case Value::Kind::string: return a.s == b.s;
    case Value::Kind::array: return a.arr == b.arr;
    }
    return false;
}

bool loose_eq(const Value& a, const Value& b) {
    if (a.kind == b.kind) return strict_eq(a, b);
    if ((a.kind == Value::Kind::null_v && b.kind == Value::Kind::undefined) ||
        (a.kind == Value::Kind::undefined && b.kind == Value::Kind::null_v))
        return true;
    if (a.kind == Value::Kind::number || b.kind == Value::Kind::number ||
        a.kind == Value::Kind::boolean || b.kind == Value::Kind::boolean)
        return a.to_num() == b.to_num();
    return a.to_str() == b.to_str();
}

enum class TokKind : std::uint8_t {
    eof, ident, number, string,
    kw_function, kw_var, kw_let, kw_const, kw_if, kw_else, kw_return,
    kw_while, kw_do, kw_for, kw_break, kw_continue, kw_switch, kw_case, kw_default,
    kw_true, kw_false, kw_null, kw_undefined, kw_typeof, kw_new,
    lparen, rparen, lbrace, rbrace, lbracket, rbracket,
    dot, comma, semi, colon, question,
    bang, tilde, plus, minus, star, slash, percent,
    plusplus, minusminus,
    eq, eqeq, eqeqeq, neq, neqeq, pluseq, minuseq,
    lt, le, gt, ge,
    amp, ampamp, pipe, pipepipe, caret, shl, shr, ushr,
};

struct Token {
    TokKind kind{TokKind::eof};
    std::string text;
    double num{};
};

bool tokenize(std::string_view src, std::vector<Token>& out) {
    std::size_t i = 0;
    const auto n = src.size();
    if (n >= 3 && static_cast<unsigned char>(src[0]) == 0xEF &&
        static_cast<unsigned char>(src[1]) == 0xBB && static_cast<unsigned char>(src[2]) == 0xBF)
        i = 3;
    while (i < n) {
        const char c = src[i];
        if (std::isspace(static_cast<unsigned char>(c))) { ++i; continue; }
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            i += 2;
            while (i < n && src[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) ++i;
            if (i + 1 >= n) return false;
            i += 2;
            continue;
        }
        if (c == '"' || c == '\'') {
            const char quote = c;
            ++i;
            std::string val;
            while (i < n && src[i] != quote) {
                if (src[i] == '\\' && i + 1 < n) {
                    ++i;
                    switch (src[i]) {
                    case 'n': val += '\n'; break;
                    case 'r': val += '\r'; break;
                    case 't': val += '\t'; break;
                    case '\\': val += '\\'; break;
                    case '\'': val += '\''; break;
                    case '"': val += '"'; break;
                    case '0': val += '\0'; break;
                    case 'x':
                        if (i + 2 < n) {
                            char hex[3]{src[i + 1], src[i + 2], '\0'};
                            char* end = nullptr;
                            const long v = std::strtol(hex, &end, 16);
                            if (end == hex + 2) { val += static_cast<char>(v); i += 2; break; }
                        }
                        val += 'x';
                        break;
                    default: val += src[i]; break;
                    }
                    ++i;
                } else {
                    val += src[i++];
                }
            }
            if (i >= n) return false;
            ++i;
            out.push_back({TokKind::string, std::move(val), 0.0});
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c)) ||
            (c == '.' && i + 1 < n && std::isdigit(static_cast<unsigned char>(src[i + 1])))) {
            const std::size_t start = i;
            if (c == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
                i += 2;
                while (i < n && std::isxdigit(static_cast<unsigned char>(src[i]))) ++i;
                const std::string sub(src.substr(start, i - start));
                out.push_back({TokKind::number, sub, static_cast<double>(std::strtoull(sub.c_str(), nullptr, 16))});
            } else {
                while (i < n && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                if (i < n && src[i] == '.') {
                    ++i;
                    while (i < n && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                }
                if (i < n && (src[i] == 'e' || src[i] == 'E')) {
                    ++i;
                    if (i < n && (src[i] == '+' || src[i] == '-')) ++i;
                    while (i < n && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                }
                const std::string sub(src.substr(start, i - start));
                out.push_back({TokKind::number, sub, std::strtod(sub.c_str(), nullptr)});
            }
            continue;
        }
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_' || c == '$') {
            const std::size_t start = i;
            while (i < n && (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '_' || src[i] == '$')) ++i;
            std::string word(src.substr(start, i - start));
            TokKind kind = TokKind::ident;
            if (word == "function") kind = TokKind::kw_function;
            else if (word == "var") kind = TokKind::kw_var;
            else if (word == "let") kind = TokKind::kw_let;
            else if (word == "const") kind = TokKind::kw_const;
            else if (word == "if") kind = TokKind::kw_if;
            else if (word == "else") kind = TokKind::kw_else;
            else if (word == "return") kind = TokKind::kw_return;
            else if (word == "while") kind = TokKind::kw_while;
            else if (word == "do") kind = TokKind::kw_do;
            else if (word == "for") kind = TokKind::kw_for;
            else if (word == "break") kind = TokKind::kw_break;
            else if (word == "continue") kind = TokKind::kw_continue;
            else if (word == "switch") kind = TokKind::kw_switch;
            else if (word == "case") kind = TokKind::kw_case;
            else if (word == "default") kind = TokKind::kw_default;
            else if (word == "true") kind = TokKind::kw_true;
            else if (word == "false") kind = TokKind::kw_false;
            else if (word == "null") kind = TokKind::kw_null;
            else if (word == "undefined") kind = TokKind::kw_undefined;
            else if (word == "typeof") kind = TokKind::kw_typeof;
            else if (word == "new") kind = TokKind::kw_new;
            out.push_back({kind, std::move(word), 0.0});
            continue;
        }
        const auto next = i + 1 < n ? src[i + 1] : '\0';
        const auto next2 = i + 2 < n ? src[i + 2] : '\0';
        if (c == '=' && next == '=' && next2 == '=') { out.push_back({TokKind::eqeqeq, "===", 0}); i += 3; continue; }
        if (c == '!' && next == '=' && next2 == '=') { out.push_back({TokKind::neqeq, "!==", 0}); i += 3; continue; }
        if (c == '>' && next == '>' && next2 == '>') { out.push_back({TokKind::ushr, ">>>", 0}); i += 3; continue; }
        if (c == '=' && next == '=') { out.push_back({TokKind::eqeq, "==", 0}); i += 2; continue; }
        if (c == '!' && next == '=') { out.push_back({TokKind::neq, "!=", 0}); i += 2; continue; }
        if (c == '<' && next == '=') { out.push_back({TokKind::le, "<=", 0}); i += 2; continue; }
        if (c == '>' && next == '=') { out.push_back({TokKind::ge, ">=", 0}); i += 2; continue; }
        if (c == '&' && next == '&') { out.push_back({TokKind::ampamp, "&&", 0}); i += 2; continue; }
        if (c == '|' && next == '|') { out.push_back({TokKind::pipepipe, "||", 0}); i += 2; continue; }
        if (c == '<' && next == '<') { out.push_back({TokKind::shl, "<<", 0}); i += 2; continue; }
        if (c == '>' && next == '>') { out.push_back({TokKind::shr, ">>", 0}); i += 2; continue; }
        if (c == '+' && next == '+') { out.push_back({TokKind::plusplus, "++", 0}); i += 2; continue; }
        if (c == '-' && next == '-') { out.push_back({TokKind::minusminus, "--", 0}); i += 2; continue; }
        if (c == '+' && next == '=') { out.push_back({TokKind::pluseq, "+=", 0}); i += 2; continue; }
        if (c == '-' && next == '=') { out.push_back({TokKind::minuseq, "-=", 0}); i += 2; continue; }

        TokKind single = TokKind::eof;
        switch (c) {
        case '(': single = TokKind::lparen; break;
        case ')': single = TokKind::rparen; break;
        case '{': single = TokKind::lbrace; break;
        case '}': single = TokKind::rbrace; break;
        case '[': single = TokKind::lbracket; break;
        case ']': single = TokKind::rbracket; break;
        case '.': single = TokKind::dot; break;
        case ',': single = TokKind::comma; break;
        case ';': single = TokKind::semi; break;
        case ':': single = TokKind::colon; break;
        case '?': single = TokKind::question; break;
        case '!': single = TokKind::bang; break;
        case '~': single = TokKind::tilde; break;
        case '+': single = TokKind::plus; break;
        case '-': single = TokKind::minus; break;
        case '*': single = TokKind::star; break;
        case '/': single = TokKind::slash; break;
        case '%': single = TokKind::percent; break;
        case '=': single = TokKind::eq; break;
        case '<': single = TokKind::lt; break;
        case '>': single = TokKind::gt; break;
        case '&': single = TokKind::amp; break;
        case '|': single = TokKind::pipe; break;
        case '^': single = TokKind::caret; break;
        default: return false;
        }
        out.push_back({single, std::string(1, c), 0.0});
        ++i;
    }
    out.push_back({TokKind::eof, {}, 0.0});
    return true;
}

struct Expr;
struct Stmt;
using ExprPtr = std::unique_ptr<Expr>;
using StmtPtr = std::unique_ptr<Stmt>;

struct Expr {
    enum class Kind : std::uint8_t { literal, ident, array_lit, unary, binary, ternary, call, member, index } kind;
    Value lit;
    std::string name;
    TokKind op{TokKind::eof};
    bool postfix{};
    ExprPtr a, b, c;
    std::vector<ExprPtr> list;
};

struct SwitchCase {
    ExprPtr match;   // null for default
    std::vector<StmtPtr> body;
};

struct Stmt {
    enum class Kind : std::uint8_t {
        block, var_decl, if_stmt, while_stmt, do_while, for_stmt, switch_stmt,
        return_stmt, break_stmt, continue_stmt, func_decl, expr_stmt
    } kind;
    std::string name;
    std::vector<std::string> params;
    std::vector<std::pair<std::string, ExprPtr>> vars;
    ExprPtr e1, e2;
    StmtPtr s1, s2, s3;
    std::vector<StmtPtr> stmts;
    std::vector<SwitchCase> cases;
};

class Parser {
public:
    explicit Parser(const std::vector<Token>& tokens) : tokens_(tokens) {}

    bool parse_program(std::vector<StmtPtr>& out) {
        while (!at(TokKind::eof)) {
            if (match(TokKind::semi)) continue;
            auto stmt = parse_stmt(0);
            if (!stmt || failed_) return false;
            out.push_back(std::move(stmt));
        }
        return !failed_;
    }

private:
    static constexpr int max_depth = 64;
    const std::vector<Token>& tokens_;
    std::size_t pos_{};
    bool failed_{};

    const Token& peek(std::size_t offset = 0) const {
        const auto idx = std::min(pos_ + offset, tokens_.size() - 1);
        return tokens_[idx];
    }
    bool at(TokKind k) const { return peek().kind == k; }
    bool match(TokKind k) {
        if (!at(k)) return false;
        ++pos_;
        return true;
    }
    bool expect(TokKind k) {
        if (!match(k)) { failed_ = true; return false; }
        return true;
    }
    void optional_semi() { static_cast<void>(match(TokKind::semi)); }

    StmtPtr parse_stmt(int depth) {
        if (depth > max_depth) { failed_ = true; return nullptr; }
        if (at(TokKind::lbrace)) return parse_block(depth + 1);
        if (match(TokKind::kw_function)) return parse_func_decl(depth + 1);
        if (match(TokKind::kw_var) || match(TokKind::kw_let) || match(TokKind::kw_const)) {
            auto s = parse_var_decl(depth + 1);
            optional_semi();
            return s;
        }
        if (match(TokKind::kw_if)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::if_stmt;
            if (!expect(TokKind::lparen)) return nullptr;
            s->e1 = parse_expr(depth + 1);
            if (!expect(TokKind::rparen)) return nullptr;
            s->s1 = parse_stmt(depth + 1);
            if (match(TokKind::kw_else)) s->s2 = parse_stmt(depth + 1);
            return s;
        }
        if (match(TokKind::kw_while)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::while_stmt;
            if (!expect(TokKind::lparen)) return nullptr;
            s->e1 = parse_expr(depth + 1);
            if (!expect(TokKind::rparen)) return nullptr;
            s->s1 = parse_stmt(depth + 1);
            return s;
        }
        if (match(TokKind::kw_do)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::do_while;
            s->s1 = parse_stmt(depth + 1);
            if (!expect(TokKind::kw_while) || !expect(TokKind::lparen)) return nullptr;
            s->e1 = parse_expr(depth + 1);
            if (!expect(TokKind::rparen)) return nullptr;
            optional_semi();
            return s;
        }
        if (match(TokKind::kw_for)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::for_stmt;
            if (!expect(TokKind::lparen)) return nullptr;
            if (!at(TokKind::semi)) {
                if (match(TokKind::kw_var) || match(TokKind::kw_let) || match(TokKind::kw_const)) {
                    s->s1 = parse_var_decl(depth + 1);
                } else {
                    auto init = std::make_unique<Stmt>();
                    init->kind = Stmt::Kind::expr_stmt;
                    init->e1 = parse_expr(depth + 1);
                    s->s1 = std::move(init);
                }
            }
            if (!expect(TokKind::semi)) return nullptr;
            if (!at(TokKind::semi)) s->e1 = parse_expr(depth + 1);
            if (!expect(TokKind::semi)) return nullptr;
            if (!at(TokKind::rparen)) s->e2 = parse_expr(depth + 1);
            if (!expect(TokKind::rparen)) return nullptr;
            s->s2 = parse_stmt(depth + 1);
            return s;
        }
        if (match(TokKind::kw_switch)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::switch_stmt;
            if (!expect(TokKind::lparen)) return nullptr;
            s->e1 = parse_expr(depth + 1);
            if (!expect(TokKind::rparen) || !expect(TokKind::lbrace)) return nullptr;
            while (!at(TokKind::rbrace) && !at(TokKind::eof)) {
                SwitchCase sc;
                if (match(TokKind::kw_case)) {
                    sc.match = parse_expr(depth + 1);
                    if (!expect(TokKind::colon)) return nullptr;
                } else if (match(TokKind::kw_default)) {
                    if (!expect(TokKind::colon)) return nullptr;
                } else {
                    failed_ = true;
                    return nullptr;
                }
                while (!at(TokKind::kw_case) && !at(TokKind::kw_default) && !at(TokKind::rbrace) && !at(TokKind::eof)) {
                    if (match(TokKind::semi)) continue;
                    auto inner = parse_stmt(depth + 1);
                    if (!inner) return nullptr;
                    sc.body.push_back(std::move(inner));
                }
                s->cases.push_back(std::move(sc));
            }
            if (!expect(TokKind::rbrace)) return nullptr;
            return s;
        }
        if (match(TokKind::kw_return)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::return_stmt;
            if (!at(TokKind::semi) && !at(TokKind::rbrace) && !at(TokKind::eof))
                s->e1 = parse_expr(depth + 1);
            optional_semi();
            return s;
        }
        if (match(TokKind::kw_break)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::break_stmt;
            optional_semi();
            return s;
        }
        if (match(TokKind::kw_continue)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::continue_stmt;
            optional_semi();
            return s;
        }
        if (match(TokKind::semi)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Kind::block;
            return s;
        }
        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::Kind::expr_stmt;
        s->e1 = parse_expr(depth + 1);
        optional_semi();
        return s;
    }

    StmtPtr parse_block(int depth) {
        if (!expect(TokKind::lbrace)) return nullptr;
        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::Kind::block;
        while (!at(TokKind::rbrace) && !at(TokKind::eof)) {
            if (match(TokKind::semi)) continue;
            auto inner = parse_stmt(depth + 1);
            if (!inner || failed_) return nullptr;
            s->stmts.push_back(std::move(inner));
        }
        if (!expect(TokKind::rbrace)) return nullptr;
        return s;
    }

    StmtPtr parse_func_decl(int depth) {
        if (!at(TokKind::ident)) { failed_ = true; return nullptr; }
        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::Kind::func_decl;
        s->name = tokens_[pos_++].text;
        if (!expect(TokKind::lparen)) return nullptr;
        if (!at(TokKind::rparen)) {
            do {
                if (!at(TokKind::ident)) { failed_ = true; return nullptr; }
                s->params.push_back(tokens_[pos_++].text);
            } while (match(TokKind::comma));
        }
        if (!expect(TokKind::rparen) || !expect(TokKind::lbrace)) return nullptr;
        while (!at(TokKind::rbrace) && !at(TokKind::eof)) {
            if (match(TokKind::semi)) continue;
            auto inner = parse_stmt(depth + 1);
            if (!inner || failed_) return nullptr;
            s->stmts.push_back(std::move(inner));
        }
        if (!expect(TokKind::rbrace)) return nullptr;
        return s;
    }

    StmtPtr parse_var_decl(int depth) {
        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::Kind::var_decl;
        do {
            if (!at(TokKind::ident)) { failed_ = true; return nullptr; }
            std::string name = tokens_[pos_++].text;
            ExprPtr init;
            if (match(TokKind::eq)) init = parse_expr(depth + 1);
            s->vars.emplace_back(std::move(name), std::move(init));
        } while (match(TokKind::comma));
        return s;
    }

    ExprPtr parse_expr(int depth) { return parse_assign(depth); }

    ExprPtr parse_assign(int depth) {
        if (depth > max_depth) { failed_ = true; return nullptr; }
        auto lhs = parse_ternary(depth + 1);
        if (!lhs) return nullptr;
        if (at(TokKind::eq) || at(TokKind::pluseq) || at(TokKind::minuseq)) {
            const auto op = tokens_[pos_++].kind;
            auto rhs = parse_assign(depth + 1);
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::binary;
            e->op = op;
            e->a = std::move(lhs);
            e->b = std::move(rhs);
            return e;
        }
        return lhs;
    }

    ExprPtr parse_ternary(int depth) {
        auto cond = parse_or(depth);
        if (!cond) return nullptr;
        if (match(TokKind::question)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::ternary;
            e->a = std::move(cond);
            e->b = parse_expr(depth + 1);
            if (!expect(TokKind::colon)) return nullptr;
            e->c = parse_expr(depth + 1);
            return e;
        }
        return cond;
    }

    template <class Next>
    ExprPtr parse_left(int depth, Next next, std::initializer_list<TokKind> ops) {
        auto lhs = next(depth);
        while (lhs) {
            TokKind matched = TokKind::eof;
            for (const auto k : ops) if (at(k)) { matched = k; break; }
            if (matched == TokKind::eof) break;
            ++pos_;
            auto rhs = next(depth);
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::binary;
            e->op = matched;
            e->a = std::move(lhs);
            e->b = std::move(rhs);
            lhs = std::move(e);
        }
        return lhs;
    }

    ExprPtr parse_or(int d) { return parse_left(d, [this](int x) { return parse_and(x); }, {TokKind::pipepipe}); }
    ExprPtr parse_and(int d) { return parse_left(d, [this](int x) { return parse_bitor(x); }, {TokKind::ampamp}); }
    ExprPtr parse_bitor(int d) { return parse_left(d, [this](int x) { return parse_bitxor(x); }, {TokKind::pipe}); }
    ExprPtr parse_bitxor(int d) { return parse_left(d, [this](int x) { return parse_bitand(x); }, {TokKind::caret}); }
    ExprPtr parse_bitand(int d) { return parse_left(d, [this](int x) { return parse_equality(x); }, {TokKind::amp}); }
    ExprPtr parse_equality(int d) {
        return parse_left(d, [this](int x) { return parse_relational(x); },
                          {TokKind::eqeq, TokKind::neq, TokKind::eqeqeq, TokKind::neqeq});
    }
    ExprPtr parse_relational(int d) {
        return parse_left(d, [this](int x) { return parse_shift(x); },
                          {TokKind::lt, TokKind::le, TokKind::gt, TokKind::ge});
    }
    ExprPtr parse_shift(int d) {
        return parse_left(d, [this](int x) { return parse_additive(x); },
                          {TokKind::shl, TokKind::shr, TokKind::ushr});
    }
    ExprPtr parse_additive(int d) {
        return parse_left(d, [this](int x) { return parse_multiplicative(x); }, {TokKind::plus, TokKind::minus});
    }
    ExprPtr parse_multiplicative(int d) {
        return parse_left(d, [this](int x) { return parse_unary(x); }, {TokKind::star, TokKind::slash, TokKind::percent});
    }

    ExprPtr parse_unary(int depth) {
        if (depth > max_depth) { failed_ = true; return nullptr; }
        if (at(TokKind::bang) || at(TokKind::minus) || at(TokKind::plus) || at(TokKind::tilde) ||
            at(TokKind::kw_typeof) || at(TokKind::plusplus) || at(TokKind::minusminus)) {
            const auto op = tokens_[pos_++].kind;
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::unary;
            e->op = op;
            e->a = parse_unary(depth + 1);
            return e;
        }
        if (match(TokKind::kw_new)) return parse_postfix(depth + 1);
        return parse_postfix(depth);
    }

    ExprPtr parse_postfix(int depth) {
        auto expr = parse_primary(depth);
        while (expr) {
            if (match(TokKind::lparen)) {
                auto call = std::make_unique<Expr>();
                call->kind = Expr::Kind::call;
                call->a = std::move(expr);
                if (!at(TokKind::rparen)) {
                    do {
                        auto arg = parse_expr(depth + 1);
                        if (!arg) return nullptr;
                        call->list.push_back(std::move(arg));
                    } while (match(TokKind::comma));
                }
                if (!expect(TokKind::rparen)) return nullptr;
                expr = std::move(call);
            } else if (match(TokKind::dot)) {
                if (!at(TokKind::ident)) { failed_ = true; return nullptr; }
                auto mem = std::make_unique<Expr>();
                mem->kind = Expr::Kind::member;
                mem->a = std::move(expr);
                mem->name = tokens_[pos_++].text;
                expr = std::move(mem);
            } else if (match(TokKind::lbracket)) {
                auto idx = std::make_unique<Expr>();
                idx->kind = Expr::Kind::index;
                idx->a = std::move(expr);
                idx->b = parse_expr(depth + 1);
                if (!expect(TokKind::rbracket)) return nullptr;
                expr = std::move(idx);
            } else if (at(TokKind::plusplus) || at(TokKind::minusminus)) {
                auto u = std::make_unique<Expr>();
                u->kind = Expr::Kind::unary;
                u->op = tokens_[pos_++].kind;
                u->postfix = true;
                u->a = std::move(expr);
                expr = std::move(u);
            } else {
                break;
            }
        }
        return expr;
    }

    ExprPtr parse_primary(int depth) {
        if (depth > max_depth) { failed_ = true; return nullptr; }
        if (at(TokKind::number)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::literal;
            e->lit = Value::make_num(tokens_[pos_++].num);
            return e;
        }
        if (at(TokKind::string)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::literal;
            e->lit = Value::make_str(tokens_[pos_++].text);
            return e;
        }
        if (match(TokKind::kw_true)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::literal;
            e->lit = Value::make_bool(true);
            return e;
        }
        if (match(TokKind::kw_false)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::literal;
            e->lit = Value::make_bool(false);
            return e;
        }
        if (match(TokKind::kw_null)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::literal;
            e->lit = Value::null_val();
            return e;
        }
        if (match(TokKind::kw_undefined)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::literal;
            e->lit = Value::undef();
            return e;
        }
        if (at(TokKind::ident)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::ident;
            e->name = tokens_[pos_++].text;
            return e;
        }
        if (match(TokKind::lparen)) {
            auto inner = parse_expr(depth + 1);
            if (!expect(TokKind::rparen)) return nullptr;
            return inner;
        }
        if (match(TokKind::lbracket)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::array_lit;
            if (!at(TokKind::rbracket)) {
                do {
                    if (at(TokKind::rbracket)) break;
                    auto elem = parse_expr(depth + 1);
                    if (!elem) return nullptr;
                    e->list.push_back(std::move(elem));
                } while (match(TokKind::comma));
            }
            if (!expect(TokKind::rbracket)) return nullptr;
            return e;
        }
        failed_ = true;
        return nullptr;
    }
};

class Evaluator {
public:
    Result<std::string> run(const std::vector<StmtPtr>& program, std::string_view url, std::string_view host) {
        scopes_.emplace_back();
        // Register top-level function declarations first (JS hoisting).
        for (const auto& stmt : program)
            if (stmt->kind == Stmt::Kind::func_decl) functions_[stmt->name] = stmt.get();
        // Execute top-level statements (var declarations / setup).
        for (const auto& stmt : program) {
            if (stmt->kind == Stmt::Kind::func_decl) continue;
            if (exec(*stmt) == Flow::error) return error_;
        }
        const Stmt* entry = nullptr;
        if (const auto it = functions_.find("FindProxyForURL"); it != functions_.end()) entry = it->second;
        else if (const auto it2 = functions_.find("FindProxyForURLEx"); it2 != functions_.end()) entry = it2->second;
        if (!entry) return Error::io;

        const std::vector<Value> args{Value::make_str(std::string(url)), Value::make_str(std::string(host))};
        Value result;
        if (!call_user(*entry, args, result)) return error_;
        if (result.kind != Value::Kind::string) return Error::io;
        return result.s;
    }

private:
    enum class Flow : std::uint8_t { normal, returned, broke, continued, error };
    static constexpr std::size_t max_steps = 200000;
    static constexpr int max_call_depth = 32;

    std::vector<std::map<std::string, Value>> scopes_;
    std::map<std::string, const Stmt*> functions_;
    Value return_value_;
    std::size_t steps_{};
    int depth_{};
    Error error_{Error::none};

    bool step() {
        if (++steps_ > max_steps) { error_ = Error::timed_out; return false; }
        return true;
    }
    bool fail(Error e = Error::io) {
        if (error_ == Error::none) error_ = e;
        return false;
    }

    Value get_var(const std::string& name) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
            if (const auto found = it->find(name); found != it->end()) return found->second;
        return Value::undef();
    }
    void set_var(const std::string& name, Value val) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
            if (const auto found = it->find(name); found != it->end()) { found->second = std::move(val); return; }
        scopes_.back()[name] = std::move(val);
    }
    void declare_var(const std::string& name, Value val) { scopes_.back()[name] = std::move(val); }

    bool call_user(const Stmt& fn, const std::vector<Value>& args, Value& out) {
        if (depth_ >= max_call_depth) return fail(Error::io);
        ++depth_;
        scopes_.emplace_back();
        for (std::size_t i = 0; i < fn.params.size(); ++i)
            declare_var(fn.params[i], i < args.size() ? args[i] : Value::undef());
        out = Value::undef();
        Flow flow = Flow::normal;
        for (const auto& stmt : fn.stmts) {
            flow = exec(*stmt);
            if (flow != Flow::normal) break;
        }
        if (flow == Flow::returned) out = std::move(return_value_);
        scopes_.pop_back();
        --depth_;
        return flow != Flow::error;
    }

    static std::tm current_time(bool gmt) {
        const std::time_t now = std::time(nullptr);
        std::tm out{};
        if (gmt) gmtime_r(&now, &out);
        else localtime_r(&now, &out);
        return out;
    }

    static int weekday_index(std::string_view text) {
        const auto u = uppered(text);
        static constexpr std::array<const char*, 7> names{"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
        for (int i = 0; i < 7; ++i) if (u == names[static_cast<std::size_t>(i)]) return i;
        return -1;
    }

    static int month_index(std::string_view text) {
        const auto u = uppered(text);
        static constexpr std::array<const char*, 12> names{
            "JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
        for (int i = 0; i < 12; ++i) if (u == names[static_cast<std::size_t>(i)]) return i;
        return -1;
    }

    bool call_builtin(const std::string& name, const std::vector<Value>& args, Value& out) {
        const auto arg_str = [&](std::size_t idx) -> std::string {
            return idx < args.size() ? args[idx].to_str() : std::string{};
        };
        if (name == "isPlainHostName") {
            const auto h = arg_str(0);
            out = Value::make_bool(h.find('.') == std::string::npos);
            return true;
        }
        if (name == "dnsDomainIs") {
            const auto h = lowered(arg_str(0)), d = lowered(arg_str(1));
            out = Value::make_bool(h.size() >= d.size() && h.compare(h.size() - d.size(), d.size(), d) == 0);
            return true;
        }
        if (name == "localHostOrDomainIs") {
            const auto h = lowered(arg_str(0)), hd = lowered(arg_str(1));
            const auto prefix = h + ".";
            out = Value::make_bool(h == hd || (hd.size() >= prefix.size() && hd.compare(0, prefix.size(), prefix) == 0));
            return true;
        }
        if (name == "shExpMatch") {
            out = Value::make_bool(sh_exp_match(arg_str(0), arg_str(1)));
            return true;
        }
        if (name == "dnsDomainLevels") {
            const auto h = arg_str(0);
            out = Value::make_num(static_cast<double>(std::count(h.begin(), h.end(), '.')));
            return true;
        }
        if (name == "dnsResolve") {
            const auto resolved = pac_dns_resolve(arg_str(0));
            out = resolved.empty() ? Value::null_val() : Value::make_str(resolved);
            return true;
        }
        if (name == "isResolvable") {
            out = Value::make_bool(!pac_dns_resolve(arg_str(0)).empty());
            return true;
        }
        if (name == "isInNet") {
            const auto h = arg_str(0), pat = arg_str(1), mask = arg_str(2);
            std::uint32_t ip{}, pat_ip{}, mask_ip{};
            if (!parse_ipv4(h, ip)) {
                const auto resolved = pac_dns_resolve(h);
                if (resolved.empty() || !parse_ipv4(resolved, ip)) {
                    out = Value::make_bool(false);
                    return true;
                }
            }
            if (!parse_ipv4(pat, pat_ip) || !parse_ipv4(mask, mask_ip)) {
                out = Value::make_bool(false);
                return true;
            }
            out = Value::make_bool((ip & mask_ip) == (pat_ip & mask_ip));
            return true;
        }
        if (name == "myIpAddress") {
            out = Value::make_str(pac_my_ip_address());
            return true;
        }
        if (name == "weekdayRange") {
            bool gmt = !args.empty() && uppered(args.back().to_str()) == "GMT";
            const std::size_t count = gmt ? args.size() - 1 : args.size();
            if (count < 1) { out = Value::make_bool(false); return true; }
            const int d1 = weekday_index(args[0].to_str());
            const int d2 = count >= 2 ? weekday_index(args[1].to_str()) : d1;
            if (d1 < 0 || d2 < 0) { out = Value::make_bool(false); return true; }
            const int cur = current_time(gmt).tm_wday;
            out = Value::make_bool(d1 <= d2 ? (cur >= d1 && cur <= d2) : (cur >= d1 || cur <= d2));
            return true;
        }
        if (name == "timeRange") {
            bool gmt = !args.empty() && args.back().kind == Value::Kind::string && uppered(args.back().s) == "GMT";
            const std::size_t count = gmt ? args.size() - 1 : args.size();
            const auto tm = current_time(gmt);
            const auto num = [&](std::size_t idx) { return static_cast<int>(args[idx].to_num()); };
            bool match = false;
            if (count == 1) {
                match = tm.tm_hour == num(0);
            } else if (count == 2) {
                const int h1 = num(0), h2 = num(1);
                match = h1 <= h2 ? (tm.tm_hour >= h1 && tm.tm_hour <= h2) : (tm.tm_hour >= h1 || tm.tm_hour <= h2);
            } else if (count == 4) {
                const int cur = tm.tm_hour * 60 + tm.tm_min;
                const int lo = num(0) * 60 + num(1), hi = num(2) * 60 + num(3);
                match = lo <= hi ? (cur >= lo && cur <= hi) : (cur >= lo || cur <= hi);
            } else if (count == 6) {
                const int cur = tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;
                const int lo = num(0) * 3600 + num(1) * 60 + num(2), hi = num(3) * 3600 + num(4) * 60 + num(5);
                match = lo <= hi ? (cur >= lo && cur <= hi) : (cur >= lo || cur <= hi);
            }
            out = Value::make_bool(match);
            return true;
        }
        if (name == "dateRange") {
            bool gmt = !args.empty() && args.back().kind == Value::Kind::string && uppered(args.back().s) == "GMT";
            const std::size_t count = gmt ? args.size() - 1 : args.size();
            const auto tm = current_time(gmt);
            const int cur_day = tm.tm_mday, cur_mon = tm.tm_mon, cur_year = tm.tm_year + 1900;
            bool match = false;
            if (count == 1) {
                if (args[0].kind == Value::Kind::string) match = month_index(args[0].s) == cur_mon;
                else {
                    const int v = static_cast<int>(args[0].to_num());
                    match = v > 31 ? (cur_year == v) : (cur_day == v);
                }
            } else if (count == 2) {
                if (args[0].kind == Value::Kind::string && args[1].kind == Value::Kind::string) {
                    const int m1 = month_index(args[0].s), m2 = month_index(args[1].s);
                    if (m1 >= 0 && m2 >= 0) match = m1 <= m2 ? (cur_mon >= m1 && cur_mon <= m2) : (cur_mon >= m1 || cur_mon <= m2);
                } else {
                    const int v1 = static_cast<int>(args[0].to_num()), v2 = static_cast<int>(args[1].to_num());
                    if (v1 > 31 || v2 > 31) match = cur_year >= v1 && cur_year <= v2;
                    else match = v1 <= v2 ? (cur_day >= v1 && cur_day <= v2) : (cur_day >= v1 || cur_day <= v2);
                }
            }
            out = Value::make_bool(match);
            return true;
        }
        if (name == "Array") {
            out = Value::make_arr(args);
            return true;
        }
        if (name == "String") {
            out = Value::make_str(arg_str(0));
            return true;
        }
        if (name == "Number") {
            out = Value::make_num(args.empty() ? 0.0 : args[0].to_num());
            return true;
        }
        if (name == "Boolean") {
            out = Value::make_bool(!args.empty() && args[0].to_bool());
            return true;
        }
        if (name == "parseInt") {
            const auto s = trimmed(arg_str(0));
            const int base = args.size() >= 2 ? static_cast<int>(args[1].to_num()) : 0;
            char* end = nullptr;
            const long long v = std::strtoll(s.c_str(), &end, base);
            out = Value::make_num(end && end != s.c_str() ? static_cast<double>(v) : std::numeric_limits<double>::quiet_NaN());
            return true;
        }
        if (name == "alert") {
            out = Value::undef();
            return true;
        }
        return false;
    }

    bool call_method(const Value& obj, const std::string& prop, const std::vector<Value>& args, Value& out) {
        if (obj.kind == Value::Kind::string) {
            const std::string& s = obj.s;
            if (prop == "toLowerCase") { out = Value::make_str(lowered(s)); return true; }
            if (prop == "toUpperCase") { out = Value::make_str(uppered(s)); return true; }
            if (prop == "trim") { out = Value::make_str(trimmed(s)); return true; }
            if (prop == "indexOf") {
                const auto needle = args.empty() ? std::string("undefined") : args[0].to_str();
                std::size_t from = 0;
                if (args.size() >= 2) {
                    const double f = args[1].to_num();
                    if (!std::isnan(f) && f > 0) from = static_cast<std::size_t>(std::min<double>(f, static_cast<double>(s.size())));
                }
                const auto pos = s.find(needle, from);
                out = Value::make_num(pos == std::string::npos ? -1.0 : static_cast<double>(pos));
                return true;
            }
            if (prop == "lastIndexOf") {
                const auto needle = args.empty() ? std::string("undefined") : args[0].to_str();
                std::size_t from = std::string::npos;
                if (args.size() >= 2) {
                    const double f = args[1].to_num();
                    if (!std::isnan(f)) from = f < 0 ? 0 : static_cast<std::size_t>(f);
                }
                const auto pos = s.rfind(needle, from);
                out = Value::make_num(pos == std::string::npos ? -1.0 : static_cast<double>(pos));
                return true;
            }
            if (prop == "substring") {
                const auto clamp = [&](double v) -> std::size_t {
                    if (std::isnan(v) || v <= 0) return 0;
                    return static_cast<std::size_t>(std::min<double>(v, static_cast<double>(s.size())));
                };
                std::size_t a = args.empty() ? 0 : clamp(args[0].to_num());
                std::size_t b = args.size() >= 2 ? clamp(args[1].to_num()) : s.size();
                if (a > b) std::swap(a, b);
                out = Value::make_str(s.substr(a, b - a));
                return true;
            }
            if (prop == "substr") {
                const auto len_s = static_cast<std::int64_t>(s.size());
                std::int64_t start = args.empty() ? 0 : static_cast<std::int64_t>(args[0].to_num());
                if (start < 0) start = std::max<std::int64_t>(0, len_s + start);
                if (start >= len_s) { out = Value::make_str({}); return true; }
                std::int64_t count = args.size() >= 2 ? static_cast<std::int64_t>(args[1].to_num()) : (len_s - start);
                if (count < 0) count = 0;
                out = Value::make_str(s.substr(static_cast<std::size_t>(start), static_cast<std::size_t>(count)));
                return true;
            }
            if (prop == "slice") {
                const auto norm = [&](double v) -> std::size_t {
                    if (std::isnan(v)) return 0;
                    const auto iv = static_cast<std::int64_t>(v);
                    const auto sz = static_cast<std::int64_t>(s.size());
                    const auto adj = iv < 0 ? std::max<std::int64_t>(0, sz + iv) : std::min<std::int64_t>(sz, iv);
                    return static_cast<std::size_t>(adj);
                };
                const std::size_t a = args.empty() ? 0 : norm(args[0].to_num());
                const std::size_t b = args.size() >= 2 ? norm(args[1].to_num()) : s.size();
                out = Value::make_str(a < b ? s.substr(a, b - a) : std::string{});
                return true;
            }
            if (prop == "startsWith") {
                const auto p = args.empty() ? std::string("undefined") : args[0].to_str();
                out = Value::make_bool(s.size() >= p.size() && s.compare(0, p.size(), p) == 0);
                return true;
            }
            if (prop == "endsWith") {
                const auto p = args.empty() ? std::string("undefined") : args[0].to_str();
                out = Value::make_bool(s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0);
                return true;
            }
            if (prop == "includes") {
                const auto p = args.empty() ? std::string("undefined") : args[0].to_str();
                out = Value::make_bool(s.find(p) != std::string::npos);
                return true;
            }
            if (prop == "charAt") {
                const double idx = args.empty() ? 0.0 : args[0].to_num();
                if (std::isnan(idx) || idx < 0 || idx >= static_cast<double>(s.size())) out = Value::make_str({});
                else out = Value::make_str(std::string(1, s[static_cast<std::size_t>(idx)]));
                return true;
            }
            if (prop == "charCodeAt") {
                const double idx = args.empty() ? 0.0 : args[0].to_num();
                if (std::isnan(idx) || idx < 0 || idx >= static_cast<double>(s.size()))
                    out = Value::make_num(std::numeric_limits<double>::quiet_NaN());
                else
                    out = Value::make_num(static_cast<unsigned char>(s[static_cast<std::size_t>(idx)]));
                return true;
            }
            if (prop == "split") {
                std::vector<Value> parts;
                if (args.empty() || args[0].kind == Value::Kind::undefined) {
                    parts.push_back(Value::make_str(s));
                } else {
                    const auto sep = args[0].to_str();
                    if (sep.empty()) {
                        for (const char ch : s) parts.push_back(Value::make_str(std::string(1, ch)));
                    } else {
                        std::size_t at = 0;
                        for (;;) {
                            const auto pos = s.find(sep, at);
                            if (pos == std::string::npos) { parts.push_back(Value::make_str(s.substr(at))); break; }
                            parts.push_back(Value::make_str(s.substr(at, pos - at)));
                            at = pos + sep.size();
                        }
                    }
                }
                out = Value::make_arr(std::move(parts));
                return true;
            }
        } else if (obj.kind == Value::Kind::array && obj.arr) {
            if (prop == "join") {
                const std::string sep = args.empty() || args[0].kind == Value::Kind::undefined ? "," : args[0].to_str();
                std::string joined;
                for (std::size_t i = 0; i < obj.arr->size(); ++i) {
                    if (i) joined += sep;
                    const auto& item = (*obj.arr)[i];
                    if (item.kind != Value::Kind::undefined && item.kind != Value::Kind::null_v) joined += item.to_str();
                }
                out = Value::make_str(std::move(joined));
                return true;
            }
            if (prop == "indexOf") {
                const Value target = args.empty() ? Value::undef() : args[0];
                double found = -1.0;
                for (std::size_t i = 0; i < obj.arr->size(); ++i)
                    if (strict_eq((*obj.arr)[i], target)) { found = static_cast<double>(i); break; }
                out = Value::make_num(found);
                return true;
            }
            if (prop == "includes") {
                const Value target = args.empty() ? Value::undef() : args[0];
                bool found = false;
                for (const auto& item : *obj.arr) if (strict_eq(item, target)) { found = true; break; }
                out = Value::make_bool(found);
                return true;
            }
            if (prop == "push") {
                for (const auto& a : args) obj.arr->push_back(a);
                out = Value::make_num(static_cast<double>(obj.arr->size()));
                return true;
            }
        }
        return fail(Error::io);
    }

    bool eval(const Expr& e, Value& out) {
        if (!step()) return false;
        switch (e.kind) {
        case Expr::Kind::literal:
            out = e.lit;
            return true;
        case Expr::Kind::ident:
            out = get_var(e.name);
            return true;
        case Expr::Kind::array_lit: {
            std::vector<Value> elems;
            elems.reserve(e.list.size());
            for (const auto& item : e.list) {
                Value v;
                if (!eval(*item, v)) return false;
                elems.push_back(std::move(v));
            }
            out = Value::make_arr(std::move(elems));
            return true;
        }
        case Expr::Kind::unary: {
            if (e.op == TokKind::plusplus || e.op == TokKind::minusminus) {
                if (!e.a || e.a->kind != Expr::Kind::ident) return fail();
                const double old_v = get_var(e.a->name).to_num();
                const double new_v = e.op == TokKind::plusplus ? old_v + 1.0 : old_v - 1.0;
                set_var(e.a->name, Value::make_num(new_v));
                out = Value::make_num(e.postfix ? old_v : new_v);
                return true;
            }
            Value v;
            if (!eval(*e.a, v)) return false;
            switch (e.op) {
            case TokKind::bang: out = Value::make_bool(!v.to_bool()); return true;
            case TokKind::minus: out = Value::make_num(-v.to_num()); return true;
            case TokKind::plus: out = Value::make_num(v.to_num()); return true;
            case TokKind::tilde: out = Value::make_num(static_cast<double>(~static_cast<std::int32_t>(v.to_num()))); return true;
            case TokKind::kw_typeof:
                switch (v.kind) {
                case Value::Kind::undefined: out = Value::make_str("undefined"); break;
                case Value::Kind::null_v:
                case Value::Kind::array: out = Value::make_str("object"); break;
                case Value::Kind::boolean: out = Value::make_str("boolean"); break;
                case Value::Kind::number: out = Value::make_str("number"); break;
                case Value::Kind::string: out = Value::make_str("string"); break;
                }
                return true;
            default: return fail();
            }
        }
        case Expr::Kind::ternary: {
            Value cond;
            if (!eval(*e.a, cond)) return false;
            return eval(cond.to_bool() ? *e.b : *e.c, out);
        }
        case Expr::Kind::binary: {
            if (e.op == TokKind::ampamp) {
                Value lhs;
                if (!eval(*e.a, lhs)) return false;
                if (!lhs.to_bool()) { out = std::move(lhs); return true; }
                return eval(*e.b, out);
            }
            if (e.op == TokKind::pipepipe) {
                Value lhs;
                if (!eval(*e.a, lhs)) return false;
                if (lhs.to_bool()) { out = std::move(lhs); return true; }
                return eval(*e.b, out);
            }
            if (e.op == TokKind::eq || e.op == TokKind::pluseq || e.op == TokKind::minuseq) {
                Value rhs;
                if (!eval(*e.b, rhs)) return false;
                const auto apply = [&](const Value& prev) -> Value {
                    if (e.op == TokKind::eq) return rhs;
                    if (e.op == TokKind::pluseq) {
                        if (prev.kind == Value::Kind::string || rhs.kind == Value::Kind::string)
                            return Value::make_str(prev.to_str() + rhs.to_str());
                        return Value::make_num(prev.to_num() + rhs.to_num());
                    }
                    return Value::make_num(prev.to_num() - rhs.to_num());
                };
                if (e.a->kind == Expr::Kind::ident) {
                    out = apply(get_var(e.a->name));
                    set_var(e.a->name, out);
                    return true;
                }
                if (e.a->kind == Expr::Kind::index) {
                    Value arr_v, idx_v;
                    if (!eval(*e.a->a, arr_v) || !eval(*e.a->b, idx_v)) return false;
                    if (arr_v.kind != Value::Kind::array || !arr_v.arr) return fail();
                    const auto idx = static_cast<std::int64_t>(idx_v.to_num());
                    if (idx < 0 || idx > 65536) return fail();
                    const auto uidx = static_cast<std::size_t>(idx);
                    if (uidx >= arr_v.arr->size()) arr_v.arr->resize(uidx + 1);
                    out = apply((*arr_v.arr)[uidx]);
                    (*arr_v.arr)[uidx] = out;
                    return true;
                }
                return fail();
            }
            Value lhs, rhs;
            if (!eval(*e.a, lhs) || !eval(*e.b, rhs)) return false;
            switch (e.op) {
            case TokKind::plus:
                if (lhs.kind == Value::Kind::string || rhs.kind == Value::Kind::string)
                    out = Value::make_str(lhs.to_str() + rhs.to_str());
                else
                    out = Value::make_num(lhs.to_num() + rhs.to_num());
                return true;
            case TokKind::minus: out = Value::make_num(lhs.to_num() - rhs.to_num()); return true;
            case TokKind::star: out = Value::make_num(lhs.to_num() * rhs.to_num()); return true;
            case TokKind::slash: out = Value::make_num(lhs.to_num() / rhs.to_num()); return true;
            case TokKind::percent: out = Value::make_num(std::fmod(lhs.to_num(), rhs.to_num())); return true;
            case TokKind::eqeq: out = Value::make_bool(loose_eq(lhs, rhs)); return true;
            case TokKind::neq: out = Value::make_bool(!loose_eq(lhs, rhs)); return true;
            case TokKind::eqeqeq: out = Value::make_bool(strict_eq(lhs, rhs)); return true;
            case TokKind::neqeq: out = Value::make_bool(!strict_eq(lhs, rhs)); return true;
            case TokKind::lt:
                out = Value::make_bool(lhs.kind == Value::Kind::string && rhs.kind == Value::Kind::string
                                           ? lhs.s < rhs.s : lhs.to_num() < rhs.to_num());
                return true;
            case TokKind::le:
                out = Value::make_bool(lhs.kind == Value::Kind::string && rhs.kind == Value::Kind::string
                                           ? lhs.s <= rhs.s : lhs.to_num() <= rhs.to_num());
                return true;
            case TokKind::gt:
                out = Value::make_bool(lhs.kind == Value::Kind::string && rhs.kind == Value::Kind::string
                                           ? lhs.s > rhs.s : lhs.to_num() > rhs.to_num());
                return true;
            case TokKind::ge:
                out = Value::make_bool(lhs.kind == Value::Kind::string && rhs.kind == Value::Kind::string
                                           ? lhs.s >= rhs.s : lhs.to_num() >= rhs.to_num());
                return true;
            case TokKind::amp: out = Value::make_num(static_cast<double>(static_cast<std::int32_t>(lhs.to_num()) & static_cast<std::int32_t>(rhs.to_num()))); return true;
            case TokKind::pipe: out = Value::make_num(static_cast<double>(static_cast<std::int32_t>(lhs.to_num()) | static_cast<std::int32_t>(rhs.to_num()))); return true;
            case TokKind::caret: out = Value::make_num(static_cast<double>(static_cast<std::int32_t>(lhs.to_num()) ^ static_cast<std::int32_t>(rhs.to_num()))); return true;
            case TokKind::shl: out = Value::make_num(static_cast<double>(static_cast<std::int32_t>(lhs.to_num()) << (static_cast<std::uint32_t>(rhs.to_num()) & 31U))); return true;
            case TokKind::shr: out = Value::make_num(static_cast<double>(static_cast<std::int32_t>(lhs.to_num()) >> (static_cast<std::uint32_t>(rhs.to_num()) & 31U))); return true;
            case TokKind::ushr: out = Value::make_num(static_cast<double>(static_cast<std::uint32_t>(lhs.to_num()) >> (static_cast<std::uint32_t>(rhs.to_num()) & 31U))); return true;
            default: return fail();
            }
        }
        case Expr::Kind::member: {
            Value obj;
            if (!eval(*e.a, obj)) return false;
            if (e.name == "length") {
                if (obj.kind == Value::Kind::string) { out = Value::make_num(static_cast<double>(obj.s.size())); return true; }
                if (obj.kind == Value::Kind::array && obj.arr) { out = Value::make_num(static_cast<double>(obj.arr->size())); return true; }
            }
            out = Value::undef();
            return true;
        }
        case Expr::Kind::index: {
            Value obj, idx;
            if (!eval(*e.a, obj) || !eval(*e.b, idx)) return false;
            const double d = idx.to_num();
            if (std::isnan(d) || d < 0) { out = Value::undef(); return true; }
            const auto i = static_cast<std::size_t>(d);
            if (obj.kind == Value::Kind::array && obj.arr && i < obj.arr->size()) { out = (*obj.arr)[i]; return true; }
            if (obj.kind == Value::Kind::string && i < obj.s.size()) { out = Value::make_str(std::string(1, obj.s[i])); return true; }
            out = Value::undef();
            return true;
        }
        case Expr::Kind::call: {
            if (e.a->kind == Expr::Kind::member) {
                Value obj;
                if (!eval(*e.a->a, obj)) return false;
                std::vector<Value> args;
                args.reserve(e.list.size());
                for (const auto& arg : e.list) {
                    Value v;
                    if (!eval(*arg, v)) return false;
                    args.push_back(std::move(v));
                }
                return call_method(obj, e.a->name, args, out);
            }
            std::vector<Value> args;
            args.reserve(e.list.size());
            for (const auto& arg : e.list) {
                Value v;
                if (!eval(*arg, v)) return false;
                args.push_back(std::move(v));
            }
            if (e.a->kind == Expr::Kind::ident) {
                if (const auto it = functions_.find(e.a->name); it != functions_.end())
                    return call_user(*it->second, args, out);
                if (call_builtin(e.a->name, args, out)) return true;
            }
            return fail();
        }
        }
        return fail();
    }

    Flow exec(const Stmt& s) {
        if (!step()) return Flow::error;
        switch (s.kind) {
        case Stmt::Kind::block:
            for (const auto& child : s.stmts) {
                const auto f = exec(*child);
                if (f != Flow::normal) return f;
            }
            return Flow::normal;
        case Stmt::Kind::var_decl:
            for (const auto& [name, init] : s.vars) {
                Value val = Value::undef();
                if (init && !eval(*init, val)) return Flow::error;
                declare_var(name, std::move(val));
            }
            return Flow::normal;
        case Stmt::Kind::if_stmt: {
            Value cond;
            if (!eval(*s.e1, cond)) return Flow::error;
            if (cond.to_bool()) return s.s1 ? exec(*s.s1) : Flow::normal;
            return s.s2 ? exec(*s.s2) : Flow::normal;
        }
        case Stmt::Kind::while_stmt:
            for (;;) {
                Value cond;
                if (!eval(*s.e1, cond)) return Flow::error;
                if (!cond.to_bool()) break;
                const auto f = exec(*s.s1);
                if (f == Flow::broke) break;
                if (f == Flow::returned || f == Flow::error) return f;
            }
            return Flow::normal;
        case Stmt::Kind::do_while:
            for (;;) {
                const auto f = exec(*s.s1);
                if (f == Flow::broke) break;
                if (f == Flow::returned || f == Flow::error) return f;
                Value cond;
                if (!eval(*s.e1, cond)) return Flow::error;
                if (!cond.to_bool()) break;
            }
            return Flow::normal;
        case Stmt::Kind::for_stmt:
            if (s.s1) {
                const auto f = exec(*s.s1);
                if (f != Flow::normal) return f;
            }
            for (;;) {
                if (s.e1) {
                    Value cond;
                    if (!eval(*s.e1, cond)) return Flow::error;
                    if (!cond.to_bool()) break;
                }
                const auto f = exec(*s.s2);
                if (f == Flow::broke) break;
                if (f == Flow::returned || f == Flow::error) return f;
                if (s.e2) {
                    Value ignored;
                    if (!eval(*s.e2, ignored)) return Flow::error;
                }
            }
            return Flow::normal;
        case Stmt::Kind::switch_stmt: {
            Value target;
            if (!eval(*s.e1, target)) return Flow::error;
            std::size_t matched = s.cases.size();
            std::size_t def_idx = s.cases.size();
            for (std::size_t i = 0; i < s.cases.size(); ++i) {
                if (!s.cases[i].match) { def_idx = i; continue; }
                Value cv;
                if (!eval(*s.cases[i].match, cv)) return Flow::error;
                if (strict_eq(target, cv)) { matched = i; break; }
            }
            if (matched == s.cases.size()) matched = def_idx;
            for (std::size_t i = matched; i < s.cases.size(); ++i) {
                for (const auto& stmt : s.cases[i].body) {
                    const auto f = exec(*stmt);
                    if (f == Flow::broke) return Flow::normal;
                    if (f != Flow::normal) return f;
                }
            }
            return Flow::normal;
        }
        case Stmt::Kind::return_stmt:
            return_value_ = Value::undef();
            if (s.e1 && !eval(*s.e1, return_value_)) return Flow::error;
            return Flow::returned;
        case Stmt::Kind::break_stmt: return Flow::broke;
        case Stmt::Kind::continue_stmt: return Flow::continued;
        case Stmt::Kind::func_decl:
            functions_[s.name] = &s;
            return Flow::normal;
        case Stmt::Kind::expr_stmt: {
            Value ignored;
            return eval(*s.e1, ignored) ? Flow::normal : Flow::error;
        }
        }
        return Flow::normal;
    }
};

} // namespace pac

Result<std::string> fetch_pac_script(const std::string& pac_url, std::uint32_t timeout_ms) {
    if (!has_http_scheme(pac_url)) return Error::protocol_not_supported;
    const auto pac_host = network_policy::url_host(pac_url);
    if (pac_host.empty()) return Error::invalid_argument;
    if (network_policy::loopback_only() && !network_policy::loopback_host(pac_host)) {
        network_policy::deny("PAC", pac_url);
        return Error::denied_by_policy;
    }
    if (network_policy::refuse_listed_host("PAC", pac_host, pac_url)) return Error::denied_by_policy;

    global_init();
    CURL* easy = curl_easy_init();
    if (!easy) return Error::no_memory;
    struct Cleanup { CURL* h; ~Cleanup() { curl_easy_cleanup(h); } } cleanup{easy};

    struct Buffer {
        std::string text;
        bool overflow{};
        static std::size_t write(char* data, std::size_t size, std::size_t count, void* userdata) {
            constexpr std::size_t max_bytes = 1024 * 1024;
            auto& buf = *static_cast<Buffer*>(userdata);
            const std::size_t bytes = size * count;
            if (buf.text.size() + bytes > max_bytes) {
                buf.overflow = true;
                return 0;
            }
            buf.text.append(data, bytes);
            return bytes;
        }
    } buffer;

    const long limit_ms = static_cast<long>(std::min<std::uint32_t>(timeout_ms ? timeout_ms : 10000U, 0x7fffffffU));
    curl_easy_setopt(easy, CURLOPT_URL, pac_url.c_str());
    curl_easy_setopt(easy, CURLOPT_PROXY, "");   // fetch the PAC script directly
    curl_easy_setopt(easy, CURLOPT_USERAGENT, "Alchemy PAC");
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, limit_ms);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, limit_ms);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &Buffer::write);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &buffer);

    const CURLcode code = curl_easy_perform(easy);
    if (buffer.overflow) return Error::message_too_long;
    if (code != CURLE_OK) return error_of(failure_of(code));
    long status = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300) return status == 404 ? Error::not_found : Error::io;
    if (buffer.text.empty()) return Error::io;
    return buffer.text;
}

// Translates a PAC FindProxyForURL return string ("PROXY h:p; DIRECT", "DIRECT", ...) into
// proxy-list syntax ("h:p;...", or empty string for DIRECT).
Result<std::string> translate_pac_result(std::string_view raw) {
    std::string list;
    bool saw_valid = false;
    std::size_t at = 0;
    while (at <= raw.size()) {
        const auto semi = std::min(raw.find(';', at), raw.size());
        const auto clause = trimmed(raw.substr(at, semi - at));
        at = semi + 1;
        if (clause.empty()) continue;
        const auto space = clause.find_first_of(" \t");
        const auto kind = uppered(clause.substr(0, space));
        const auto rest = space == std::string::npos ? std::string{} : trimmed(clause.substr(space + 1));
        if (kind == "DIRECT") {
            if (!list.empty()) break;   // proxies ahead of DIRECT win; caller falls back to direct
            return std::string{};
        }
        if (rest.empty() || rest.find_first_of(" \t\r\n") != std::string::npos) return Error::io;
        std::string entry;
        if (kind == "PROXY" || kind == "HTTP") {
            entry = rest;
        } else if (kind == "HTTPS") {
            entry = "https=" + rest;
        } else if (kind == "SOCKS" || kind == "SOCKS4" || kind == "SOCKS5") {
            entry = "socks=" + rest;
        } else {
            return Error::io;
        }
        if (!list.empty()) list += ';';
        list += entry;
        saw_valid = true;
    }
    if (!saw_valid) return Error::io;
    return list;
}

} // namespace

// ---- Proxies ----

Result<UserProxy> user_proxy() {
    UserProxy result;
    const auto http = environment_proxy("http_proxy", "HTTP_PROXY"), https = environment_proxy("https_proxy", "HTTPS_PROXY");
    const auto all = environment_proxy("all_proxy", "ALL_PROXY");
    if (!http.empty()) result.proxy += "http=" + http;
    if (!https.empty()) result.proxy += (result.proxy.empty() ? "" : ";") + std::string("https=") + https;
    if (!all.empty()) result.proxy += (result.proxy.empty() ? "" : ";") + all;
    const char* bypass = std::getenv("no_proxy");
    if (!bypass || !*bypass) bypass = std::getenv("NO_PROXY");
    if (bypass) {
        result.bypass = bypass;
        std::replace(result.bypass.begin(), result.bypass.end(), ',', ';');
    }
    if (const auto gs = read_gsettings_proxy(); gs && gs->mode == "auto") {
        if (!gs->autoconfig_url.empty()) result.auto_config_url = gs->autoconfig_url;
        else result.auto_discovery = true;
    }
    return result;
}

Result<std::string> auto_proxy(std::string_view script_url, std::string_view target_url, std::uint32_t timeout_ms) {
    const auto target_host = extract_url_host(target_url);
    if (target_host.empty()) return Error::invalid_argument;

    std::string pac_url(trimmed(script_url));
    if (pac_url.empty()) {
        const auto gs = read_gsettings_proxy();
        if (gs && gs->mode == "auto" && !gs->autoconfig_url.empty()) pac_url = gs->autoconfig_url;
        else return Error::not_found;
    }

    const auto script = fetch_pac_script(pac_url, timeout_ms);
    if (!script) return script.error();

    std::vector<pac::Token> tokens;
    if (!pac::tokenize(*script, tokens)) return Error::io;
    pac::Parser parser(tokens);
    std::vector<pac::StmtPtr> program;
    if (!parser.parse_program(program)) return Error::io;

    pac::Evaluator evaluator;
    const auto raw = evaluator.run(program, target_url, target_host);
    if (!raw) return raw.error();
    return translate_pac_result(*raw);
}

// ---- Sessions ----

Result<Session> Session::open(std::string_view user_agent, const Proxy& proxy) {
    global_init();
    auto state = std::make_unique<SessionState>();
    state->agent = user_agent;
    state->proxy = proxy;
    state->share = curl_share_init();
    if (!state->share) return Error::no_memory;
    curl_share_setopt(state->share, CURLSHOPT_LOCKFUNC, &SessionState::lock);
    curl_share_setopt(state->share, CURLSHOPT_UNLOCKFUNC, &SessionState::unlock);
    curl_share_setopt(state->share, CURLSHOPT_USERDATA, state.get());
    for (const auto data : {CURL_LOCK_DATA_DNS, CURL_LOCK_DATA_CONNECT})
        curl_share_setopt(state->share, CURLSHOPT_SHARE, data);
    return Session(state.release());
}

Session& Session::operator=(Session&& other) noexcept {
    if (this != &other) {
        delete static_cast<SessionState*>(handle_);
        handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
}

Session::~Session() { delete static_cast<SessionState*>(handle_); }

// ---- Requests ----

struct Request::State {
    CURL* easy{};
    CURLM* multi{};
    curl_slist* headers{};
    std::uint32_t timeout_ms{};
    bool secure{}, attached{}, done{}, head_done{};
    CURLcode result{CURLE_OK};
    std::atomic<bool> cancelled{};
    std::atomic<bool> trust_rejected{};
    bool timed_out{};
    Trust trust;
    std::exception_ptr callback_error;
    Failure failure;
    Head head, received;           // the head send() returned; the one being received
    std::vector<std::uint8_t> body; // response bytes not read yet
    std::mutex wake;                // guards `multi` against cancel()'s wakeup during cleanup

    ~State() {
        if (multi && easy && attached) curl_multi_remove_handle(multi, easy);
        if (easy) curl_easy_cleanup(easy);
        {
            std::lock_guard lock(wake);
            if (multi) curl_multi_cleanup(multi);
            multi = nullptr;
        }
        if (headers) curl_slist_free_all(headers);
    }

    template <class T>
    Result<T> fail(Failure why) {
        if (trust_rejected) why = {Failure::Kind::trust_rejected, {}};
        else if (cancelled) why = {Failure::Kind::cancelled, {}};
        else if (timed_out) why = {Failure::Kind::timed_out, {}};
        failure = std::move(why);
        return error_of(failure);
    }

    // libcurl callbacks.
    static std::size_t on_body(char* data, std::size_t size, std::size_t count, void* self) {
        auto& state = *static_cast<State*>(self);
        state.body.insert(state.body.end(), data, data + size * count);
        return size * count;
    }
    static std::size_t on_header(char* data, std::size_t size, std::size_t count, void* self) {
        auto& state = *static_cast<State*>(self);
        const std::string_view line(data, size * count);
        const auto text = trimmed(line);
        if (text.rfind("HTTP/", 0) == 0) {   // a status line: a new response (after 1xx or authentication)
            state.received = {};
            const auto space = text.find(' ');
            state.received.version = text.substr(0, space);
            if (state.received.version == "HTTP/2.0") state.received.version = "HTTP/2";
            if (space != std::string::npos) state.received.status = std::atoi(text.c_str() + space + 1);
        } else if (text.empty()) {   // the end of a head
            if (state.received.status >= 200) {
                state.head = state.received;
                state.head_done = true;
            }
        } else if (const auto colon = text.find(':'); colon != std::string::npos) {
            state.received.headers.emplace_back(text.substr(0, colon), trimmed(std::string_view(text).substr(colon + 1)));
        }
        return size * count;
    }
    static int on_progress(void* self, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        return static_cast<State*>(self)->cancelled ? 1 : 0;
    }
    // The connection is ready and nothing is sent yet: for https, the server's chain (leaf first) from
    // the connection's TLS session to the Trust callback; a refusal aborts the request.
    static int on_ready(void* self, char*, char*, int, int) {
        auto& state = *static_cast<State*>(self);
        if (!state.secure) return CURL_PREREQFUNC_OK;
        std::vector<std::vector<std::uint8_t>> chain;
        curl_tlssessioninfo* session = nullptr;
        if (curl_easy_getinfo(state.easy, CURLINFO_TLS_SSL_PTR, &session) == CURLE_OK && session && session->backend == CURLSSLBACKEND_OPENSSL &&
            session->internals) {
            const auto ssl = static_cast<SSL*>(session->internals);
            const auto add = [&](X509* certificate) {
                unsigned char* der = nullptr;
                const auto size = i2d_X509(certificate, &der);
                if (size <= 0) return;
                chain.emplace_back(der, der + size);
                OPENSSL_free(der);
            };
            const auto leaf = SSL_get0_peer_certificate(ssl);
            if (leaf) add(leaf);
            if (const auto others = SSL_get_peer_cert_chain(ssl))
                for (int index = 0; index < sk_X509_num(others); ++index) {
                    const auto certificate = sk_X509_value(others, index);
                    if (!leaf || X509_cmp(certificate, leaf) != 0) add(certificate);
                }
        }
        bool accepted = false;
        try {
            accepted = !chain.empty() && state.trust && state.trust(chain);
        } catch (...) {
            state.callback_error = std::current_exception();
        }
        if (accepted) return CURL_PREREQFUNC_OK;
        state.trust_rejected = true;
        return CURL_PREREQFUNC_ABORT;
    }

    // Runs the transfer until `ready` holds or it ends; false when it ended with an error, was
    // cancelled, or the server stayed silent for timeout_ms.
    template <class Ready>
    bool pump(Ready ready) {
        auto quiet_since = std::chrono::steady_clock::now();
        std::size_t seen = body.size();
        bool seen_head = head_done;
        while (!ready() && !done) {
            if (cancelled) return false;
            int running = 0;
            if (curl_multi_perform(multi, &running) != CURLM_OK) return false;
            for (int left = 0; const auto message = curl_multi_info_read(multi, &left);)
                if (message->msg == CURLMSG_DONE && message->easy_handle == easy) {
                    done = true;
                    result = message->data.result;
                }
            if (ready() || done) break;
            if (body.size() != seen || head_done != seen_head) {
                seen = body.size();
                seen_head = head_done;
                quiet_since = std::chrono::steady_clock::now();
            }
            const auto quiet = std::chrono::steady_clock::now() - quiet_since;
            if (timeout_ms && quiet > std::chrono::milliseconds(timeout_ms)) {
                timed_out = true;
                return false;
            }
            curl_multi_poll(multi, nullptr, 0, 100, nullptr);
        }
        return !done || result == CURLE_OK || ready();
    }
};

Request::Request(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}
Request::Request(Request&&) noexcept = default;
Request& Request::operator=(Request&&) noexcept = default;
Request::~Request() = default;

Request Request::open(const Session& session, const Target& target, const Headers& headers, std::uint32_t timeout_ms, Trust trust) {
    global_init();
    auto state = std::make_unique<State>();
    state->secure = target.secure;
    state->trust = std::move(trust);
    state->timeout_ms = timeout_ms;
    const auto* shared = static_cast<const SessionState*>(session.handle_);
    if (!shared) {
        state->failure = {Failure::Kind::other, "no HTTP session"};
        return Request(std::move(state));
    }
    if (target.host.empty() || target.host.find_first_of("/?# \t\r\n") != std::string::npos) {
        state->failure = {Failure::Kind::bad_url, {}};
        return Request(std::move(state));
    }
    state->easy = curl_easy_init();
    state->multi = curl_multi_init();
    if (!state->easy || !state->multi) {
        state->failure = {Failure::Kind::other, "libcurl could not start a transfer"};
        return Request(std::move(state));
    }
    const auto easy = state->easy;
    const bool literal6 = target.host.find(':') != std::string::npos;
    std::string url = std::string(target.secure ? "https" : "http") + "://" + (literal6 ? "[" + target.host + "]" : target.host);
    if (target.port) url += ":" + std::to_string(target.port);
    url += target.path.empty() || target.path[0] != '/' ? "/" + target.path : target.path;
    curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy, CURLOPT_SHARE, shared->share);
    curl_easy_setopt(easy, CURLOPT_USERAGENT, shared->agent.c_str());
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");   // every encoding libcurl decodes
    curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_2TLS));
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    if (target.method == "HEAD") curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
    else if (target.method != "GET") curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, target.method.c_str());
    // The Trust callback judges the chain (State::on_ready): libcurl checks neither it nor the host name,
    // and resumes no TLS session, so every new connection carries its chain.
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(easy, CURLOPT_SSL_SESSIONID_CACHE, 0L);
    curl_easy_setopt(easy, CURLOPT_PREREQFUNCTION, &State::on_ready);
    curl_easy_setopt(easy, CURLOPT_PREREQDATA, state.get());
    if (timeout_ms) curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(timeout_ms));
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &State::on_body);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, state.get());
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, &State::on_header);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, state.get());
    curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, &State::on_progress);
    curl_easy_setopt(easy, CURLOPT_XFERINFODATA, state.get());
    // Proxies: none, the session's named list, or the environment's (automatic).
    switch (shared->proxy.kind) {
    case Proxy::Kind::none: curl_easy_setopt(easy, CURLOPT_PROXY, ""); break;
    case Proxy::Kind::named: {
        const auto proxy = proxy_for(shared->proxy.list, target.secure ? "https" : "http");
        curl_easy_setopt(easy, CURLOPT_PROXY, proxy.c_str());
        auto bypass = shared->proxy.bypass;
        std::replace(bypass.begin(), bypass.end(), ';', ',');
        if (!bypass.empty()) curl_easy_setopt(easy, CURLOPT_NOPROXY, bypass.c_str());
        break;
    }
    case Proxy::Kind::automatic: break;   // libcurl reads the environment's proxies
    }
    bool expect = false;
    for (const auto& [name, value] : headers) {
        if (lowered(name) == "expect") expect = true;
        state->headers = curl_slist_append(state->headers, (name + ": " + value).c_str());
    }
    if (!expect) state->headers = curl_slist_append(state->headers, "Expect:");   // no 100-continue round trip
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, state->headers);
    return Request(std::move(state));
}

Result<Head> Request::send(ConstBytes body) {
    auto& state = *state_;
    if (state.cancelled) return state.fail<Head>({Failure::Kind::cancelled, {}});
    if (!state.easy) return state.fail<Head>(state.failure);   // opening failed
    if (state.attached) {   // again, after set_credentials
        curl_multi_remove_handle(state.multi, state.easy);
        state.attached = false;
    }
    state.done = state.head_done = state.timed_out = false;
    state.result = CURLE_OK;
    state.head = state.received = {};
    state.body.clear();
    if (!body.empty()) {
        curl_easy_setopt(state.easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
        curl_easy_setopt(state.easy, CURLOPT_COPYPOSTFIELDS, reinterpret_cast<const char*>(body.data()));
    }
    if (curl_multi_add_handle(state.multi, state.easy) != CURLM_OK) return state.fail<Head>({Failure::Kind::other, "libcurl refused the transfer"});
    state.attached = true;
    const bool ok = state.pump([&] { return state.head_done; });
    if (state.callback_error) std::rethrow_exception(std::exchange(state.callback_error, nullptr));
    if (!ok || !state.head_done) return state.fail<Head>(state.done && state.result != CURLE_OK ? failure_of(state.result) : Failure{Failure::Kind::bad_response, {}});
    state.failure = {};
    return state.head;
}

Result<std::size_t> Request::read(Bytes buffer) {
    auto& state = *state_;
    if (state.cancelled) return state.fail<std::size_t>({Failure::Kind::cancelled, {}});
    if (!state.attached) return state.fail<std::size_t>({Failure::Kind::other, "the request was not sent"});
    if (state.body.empty() && !state.done) {
        if (!state.pump([&] { return !state.body.empty(); }) && state.body.empty())
            return state.fail<std::size_t>(state.done ? failure_of(state.result) : Failure{Failure::Kind::other, {}});
    }
    if (state.body.empty()) {
        if (state.result != CURLE_OK) return state.fail<std::size_t>(failure_of(state.result));
        return std::size_t{0};
    }
    const auto count = std::min(buffer.size(), state.body.size());
    std::memcpy(buffer.data(), state.body.data(), count);
    state.body.erase(state.body.begin(), state.body.begin() + static_cast<std::ptrdiff_t>(count));
    return count;
}

// The schemes and realm of the last response's WWW-Authenticate (401) or Proxy-Authenticate (407) headers.
Result<Challenge> Request::challenge(int status) {
    const auto& state = *state_;
    if (!state.easy || !state.head_done) return Error::bad_handle;
    Challenge result;
    result.proxy = status == 407;
    const auto wanted = result.proxy ? "proxy-authenticate" : "www-authenticate";
    for (const auto& [name, value] : state.head.headers) {
        if (lowered(name) != wanted) continue;
        const auto scheme = lowered(value.substr(0, value.find(' ')));
        Scheme kind;
        if (scheme == "basic") kind = Scheme::basic;
        else if (scheme == "digest") kind = Scheme::digest;
        else if (scheme == "ntlm") kind = Scheme::ntlm;
        else if (scheme == "negotiate") kind = Scheme::negotiate;
        else continue;
        if (std::find(result.schemes.begin(), result.schemes.end(), kind) == result.schemes.end()) result.schemes.push_back(kind);
        const auto lower = lowered(value);
        if (const auto at = lower.find("realm=\""); at != std::string::npos && result.realm.empty()) {
            const auto end = value.find('"', at + 7);
            result.realm = value.substr(at + 7, end == std::string::npos ? std::string::npos : end - at - 7);
        }
    }
    return result;
}

Status Request::set_credentials(bool proxy, Scheme scheme, std::string_view user, std::string_view password) {
    auto& state = *state_;
    if (!state.easy) return Error::bad_handle;
    const auto features = curl_version_info(CURLVERSION_NOW)->features;
    unsigned long method = CURLAUTH_BASIC;
    switch (scheme) {
    case Scheme::basic: method = CURLAUTH_BASIC; break;
    case Scheme::digest: method = CURLAUTH_DIGEST; break;
    case Scheme::ntlm:
        if (!(features & CURL_VERSION_NTLM)) return Error::unsupported;
        method = CURLAUTH_NTLM;
        break;
    case Scheme::negotiate:
        if (!(features & CURL_VERSION_SPNEGO)) return Error::unsupported;
        method = CURLAUTH_NEGOTIATE;
        break;
    }
    const std::string name(user), secret(password);
    curl_easy_setopt(state.easy, proxy ? CURLOPT_PROXYAUTH : CURLOPT_HTTPAUTH, method);
    curl_easy_setopt(state.easy, proxy ? CURLOPT_PROXYUSERNAME : CURLOPT_USERNAME, name.c_str());
    curl_easy_setopt(state.easy, proxy ? CURLOPT_PROXYPASSWORD : CURLOPT_PASSWORD, secret.c_str());
    return {};
}

void Request::cancel() noexcept {
    state_->cancelled = true;
    std::lock_guard lock(state_->wake);
    if (state_->multi) curl_multi_wakeup(state_->multi);
}

Failure Request::failure() const { return state_->failure; }

} // namespace alchemy::host::http
