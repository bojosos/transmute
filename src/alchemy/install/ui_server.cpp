#include "alchemy/ui_server.hpp"
#include "alchemy/alchemy_root.hpp"
#include "alchemy/app_profiles.hpp"
#include "alchemy/host/crypto.hpp"
#include "alchemy/host/desktop.hpp"
#include "alchemy/host/files.hpp"
#include "alchemy/host/http.hpp"
#include "alchemy/host/net.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/system.hpp"
#include "alchemy/inspection.hpp"
#include "alchemy/launcher_script.hpp"
#include "alchemy/path.hpp"
#include "alchemy/runtime_libraries.hpp"
#include "alchemy/install/ui_page.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace alchemy {
namespace {

std::string json_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
    for (unsigned char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20U) {
                static constexpr char hex[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(hex[(c >> 4) & 0xfU]);
                out.push_back(hex[c & 0xfU]);
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    out.push_back('"');
    return out;
}

std::string generate_token() {
    std::random_device rd;
    std::mt19937_64 gen((static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()) ^
                        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
    static constexpr char hex[] = "0123456789abcdef";
    std::string token;
    token.reserve(32);
    for (int k = 0; k < 2; ++k) {
        const auto v = gen();
        for (int i = 0; i < 16; ++i) token.push_back(hex[(v >> (i * 4)) & 0xfU]);
    }
    return token;
}

std::string url_decode(std::string_view in) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex_val(in[i + 1]), lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (in[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

std::map<std::string, std::string> parse_query(std::string_view query) {
    std::map<std::string, std::string> out;
    std::size_t pos = 0;
    while (pos < query.size()) {
        const auto amp = query.find('&', pos);
        const auto part = query.substr(pos, amp == std::string_view::npos ? query.size() - pos : amp - pos);
        if (!part.empty()) {
            const auto eq = part.find('=');
            if (eq == std::string_view::npos) out[url_decode(part)] = {};
            else out[url_decode(part.substr(0, eq))] = url_decode(part.substr(eq + 1));
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    return out;
}

// Flat JSON object parser for string/bool fields in API request payloads.
struct JsonField {
    std::string str;
    bool boolean{};
    bool is_bool{};
};

std::map<std::string, JsonField> parse_flat_json(std::string_view body) {
    std::map<std::string, JsonField> out;
    std::size_t i = 0;
    auto skip_ws = [&] { while (i < body.size() && (body[i] == ' ' || body[i] == '\t' || body[i] == '\r' || body[i] == '\n')) ++i; };
    auto parse_str = [&]() -> std::optional<std::string> {
        skip_ws();
        if (i >= body.size() || body[i] != '"') return std::nullopt;
        ++i;
        std::string res;
        while (i < body.size() && body[i] != '"') {
            if (body[i] == '\\' && i + 1 < body.size()) {
                ++i;
                switch (body[i]) {
                case '"': res.push_back('"'); break;
                case '\\': res.push_back('\\'); break;
                case '/': res.push_back('/'); break;
                case 'b': res.push_back('\b'); break;
                case 'f': res.push_back('\f'); break;
                case 'n': res.push_back('\n'); break;
                case 'r': res.push_back('\r'); break;
                case 't': res.push_back('\t'); break;
                case 'u':
                    if (i + 4 < body.size()) {
                        unsigned code = 0;
                        for (int k = 1; k <= 4; ++k) {
                            const char c = body[i + k];
                            code <<= 4;
                            if (c >= '0' && c <= '9') code |= static_cast<unsigned>(c - '0');
                            else if (c >= 'a' && c <= 'f') code |= static_cast<unsigned>(c - 'a' + 10);
                            else if (c >= 'A' && c <= 'F') code |= static_cast<unsigned>(c - 'A' + 10);
                        }
                        if (code < 0x80U) res.push_back(static_cast<char>(code));
                        i += 4;
                    }
                    break;
                default: res.push_back(body[i]); break;
                }
            } else {
                res.push_back(body[i]);
            }
            ++i;
        }
        if (i >= body.size() || body[i] != '"') return std::nullopt;
        ++i;
        return res;
    };
    skip_ws();
    if (i >= body.size() || body[i] != '{') return out;
    ++i;
    while (i < body.size()) {
        skip_ws();
        if (i < body.size() && body[i] == '}') break;
        const auto key = parse_str();
        if (!key) break;
        skip_ws();
        if (i >= body.size() || body[i] != ':') break;
        ++i;
        skip_ws();
        if (i < body.size() && body[i] == '"') {
            if (const auto val = parse_str()) out[*key] = {*val, false, false};
        } else if (body.substr(i).starts_with("true")) {
            out[*key] = {"true", true, true};
            i += 4;
        } else if (body.substr(i).starts_with("false")) {
            out[*key] = {"false", false, true};
            i += 5;
        } else if (body.substr(i).starts_with("null")) {
            out[*key] = {{}, false, false};
            i += 4;
        } else {
            const std::size_t start = i;
            while (i < body.size() && body[i] != ',' && body[i] != '}' && body[i] != ' ' && body[i] != '\n') ++i;
            out[*key] = {std::string(body.substr(start, i - start)), false, false};
        }
        skip_ws();
        if (i < body.size() && body[i] == ',') ++i;
    }
    return out;
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::string sanitize_filename(std::string_view name) {
    std::string out;
    for (char c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_')
            out.push_back(c);
    }
    while (!out.empty() && out.front() == '.') out.erase(out.begin());
    return out.empty() ? std::string("package.zip") : out;
}

void remember_ui_root(const std::filesystem::path& root) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(root / std::filesystem::path(alchemy_root_marker), ec)) return;
    if (const auto data = host::system::known_directory(host::system::Directory::data); data && !data->empty()) {
        const auto dir = utf8_path(*data);
        std::filesystem::create_directories(dir, ec);
        std::ofstream out(dir / "ui-last-root.txt", std::ios::binary | std::ios::trunc);
        if (out) out << path_utf8(root) << '\n';
    }
}

std::optional<std::string> find_in_path(std::string_view exe) {
    const auto path_env = host::process::environment("PATH");
    if (!path_env) return std::nullopt;
#ifdef _WIN32
    constexpr char sep = ';';
#else
    constexpr char sep = ':';
#endif
    std::size_t pos = 0;
    while (pos <= path_env->size()) {
        const auto next = path_env->find(sep, pos);
        const auto dir = std::string_view(*path_env).substr(pos, next == std::string::npos ? path_env->size() - pos : next - pos);
        if (!dir.empty()) {
            const auto candidate = utf8_path(dir) / utf8_path(exe);
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec)) return path_utf8(candidate);
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    return std::nullopt;
}

std::optional<host::Handle> open_desktop_window(const std::string& url, bool keep_handle) {
    std::error_code ec;
    const auto profile_dir = std::filesystem::temp_directory_path(ec) / "alchemy-ui-profile";
#ifdef _WIN32
    const std::array<std::string, 5> candidates{
        "C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
        "C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
        "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
        "C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
        "C:\\Program Files\\BraveSoftware\\Brave-Browser\\Application\\brave.exe"};
    for (const auto& c : candidates) {
        if (!c.empty() && std::filesystem::is_regular_file(utf8_path(c), ec)) {
            host::process::Spawn sp;
            sp.program = c;
            sp.arguments = {"--app=" + url, "--window-size=1220,820", "--no-first-run", "--no-default-browser-check"};
            if (!ec) sp.arguments.push_back("--user-data-dir=" + path_utf8(profile_dir));
            sp.detached = true;
            if (auto child = host::process::spawn(sp)) {
                host::close(child->thread);
                if (keep_handle) return child->process;
                host::close(child->process);
                return std::nullopt;
            }
        }
    }
    if (const auto explorer = find_in_path("explorer.exe")) {
        host::process::Spawn sp;
        sp.program = *explorer;
        sp.arguments = {url};
        sp.detached = true;
        if (auto child = host::process::spawn(sp)) {
            host::close(child->thread);
            host::close(child->process);
        }
    }
#else
    for (const char* name : {"google-chrome", "chromium", "chromium-browser", "microsoft-edge", "brave-browser"}) {
        if (const auto bin = find_in_path(name)) {
            host::process::Spawn sp;
            sp.program = *bin;
            sp.arguments = {"--app=" + url, "--window-size=1220,820", "--no-first-run", "--no-default-browser-check"};
            if (!ec) sp.arguments.push_back("--user-data-dir=" + path_utf8(profile_dir));
            sp.detached = true;
            if (auto child = host::process::spawn(sp)) {
                host::close(child->thread);
                if (keep_handle) return child->process;
                host::close(child->process);
                return std::nullopt;
            }
        }
    }
    if (const auto xdg = find_in_path("xdg-open")) {
        host::process::Spawn sp;
        sp.program = *xdg;
        sp.arguments = {url};
        sp.detached = true;
        if (auto child = host::process::spawn(sp)) {
            host::close(child->thread);
            host::close(child->process);
        }
    }
#endif
    return std::nullopt;
}

struct ManagedProcess {
    std::string id;
    std::string bundle_name;
    std::string display_name;
    std::uint32_t pid{};
    host::Handle handle{};
    std::filesystem::path log_path;
    bool running{true};
    std::uint32_t exit_code{};
};

struct HttpRequest {
    std::string method;
    std::string path;
    std::string query;
    std::map<std::string, std::string> headers;
    std::vector<std::uint8_t> body;
};

struct HttpResponse {
    int status{200};
    std::string status_text{"OK"};
    std::string content_type{"application/json; charset=utf-8"};
    std::string content_disposition;
    std::vector<std::uint8_t> body;
};

HttpResponse json_response(std::string json, int status = 200, std::string status_text = "OK") {
    HttpResponse r;
    r.status = status;
    r.status_text = std::move(status_text);
    r.body.assign(json.begin(), json.end());
    return r;
}

HttpResponse error_response(int status, std::string_view status_text, std::string_view message) {
    return json_response("{\"error\":" + json_escape(message) + "}", status, std::string(status_text));
}

bool send_all(host::Handle sock, std::span<const std::uint8_t> data) {
    std::size_t off = 0;
    while (off < data.size()) {
        const auto sent = host::net::send(sock, std::as_bytes(data.subspan(off)));
        if (!sent) {
            if (sent.error() == host::Error::would_block) {
                static_cast<void>(host::net::ready(sock, host::net::ready_writable, 50'000'000ULL));
                continue;
            }
            return false;
        }
        if (*sent == 0) return false;
        off += *sent;
    }
    return true;
}

std::optional<HttpRequest> read_http_request(host::Handle sock) {
    constexpr std::size_t max_header_bytes = 64 * 1024;
    constexpr std::size_t max_body_bytes = 1024ULL * 1024ULL * 1024ULL; // 1 GiB for .dmg/.zip uploads
    std::vector<std::uint8_t> buf;
    buf.reserve(4096);
    std::size_t header_end = std::string::npos;
    std::array<std::uint8_t, 8192> chunk{};
    while (header_end == std::string::npos) {
        const auto rdy = host::net::ready(sock, host::net::ready_readable, 5'000'000'000ULL);
        if (!rdy || (*rdy & host::net::ready_readable) == 0) return std::nullopt;
        const auto got = host::net::receive(sock, std::as_writable_bytes(std::span(chunk)));
        if (!got || *got == 0) return std::nullopt;
        buf.insert(buf.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(*got));
        const std::string_view sv(reinterpret_cast<const char*>(buf.data()), buf.size());
        header_end = sv.find("\r\n\r\n");
        if (header_end == std::string::npos && buf.size() > max_header_bytes) return std::nullopt;
    }

    const std::string_view hdr_sv(reinterpret_cast<const char*>(buf.data()), header_end);
    const auto first_eol = hdr_sv.find("\r\n");
    const auto req_line = hdr_sv.substr(0, first_eol);
    const auto sp1 = req_line.find(' ');
    const auto sp2 = sp1 == std::string_view::npos ? std::string_view::npos : req_line.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) return std::nullopt;

    HttpRequest req;
    req.method = std::string(req_line.substr(0, sp1));
    const auto target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    const auto qm = target.find('?');
    if (qm == std::string_view::npos) {
        req.path = std::string(target);
    } else {
        req.path = std::string(target.substr(0, qm));
        req.query = std::string(target.substr(qm + 1));
    }

    std::size_t line_pos = (first_eol == std::string_view::npos) ? hdr_sv.size() : first_eol + 2;
    while (line_pos < hdr_sv.size()) {
        const auto eol = hdr_sv.find("\r\n", line_pos);
        const auto line = hdr_sv.substr(line_pos, eol == std::string_view::npos ? hdr_sv.size() - line_pos : eol - line_pos);
        if (const auto colon = line.find(':'); colon != std::string_view::npos) {
            std::string k = ascii_lower(line.substr(0, colon));
            std::size_t vpos = colon + 1;
            while (vpos < line.size() && (line[vpos] == ' ' || line[vpos] == '\t')) ++vpos;
            req.headers[std::move(k)] = std::string(line.substr(vpos));
        }
        if (eol == std::string_view::npos) break;
        line_pos = eol + 2;
    }

    std::size_t content_length = 0;
    if (const auto it = req.headers.find("content-length"); it != req.headers.end()) {
        try { content_length = static_cast<std::size_t>(std::stoull(it->second)); }
        catch (const std::exception&) { return std::nullopt; }
        if (content_length > max_body_bytes) return std::nullopt;
    }

    const std::size_t body_start = header_end + 4;
    if (content_length > 0) {
        req.body.reserve(content_length);
        if (buf.size() > body_start) {
            const std::size_t have = std::min(content_length, buf.size() - body_start);
            req.body.insert(req.body.end(), buf.begin() + static_cast<std::ptrdiff_t>(body_start),
                            buf.begin() + static_cast<std::ptrdiff_t>(body_start + have));
        }
        while (req.body.size() < content_length) {
            const auto rdy = host::net::ready(sock, host::net::ready_readable, 30'000'000'000ULL);
            if (!rdy || (*rdy & host::net::ready_readable) == 0) return std::nullopt;
            const auto got = host::net::receive(sock, std::as_writable_bytes(std::span(chunk)));
            if (!got || *got == 0) return std::nullopt;
            const std::size_t take = std::min(content_length - req.body.size(), *got);
            req.body.insert(req.body.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(take));
        }
    }
    return req;
}

void write_http_response(host::Handle sock, const HttpResponse& resp) {
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << resp.status << ' ' << resp.status_text << "\r\n"
        << "Content-Type: " << resp.content_type << "\r\n";
    if (!resp.content_disposition.empty()) {
        hdr << "Content-Disposition: " << resp.content_disposition << "\r\n";
    }
    hdr << "Content-Length: " << resp.body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "X-Content-Type-Options: nosniff\r\n"
        << "Connection: close\r\n\r\n";
    const auto h = hdr.str();
    if (!send_all(sock, std::span(reinterpret_cast<const std::uint8_t*>(h.data()), h.size()))) return;
    if (!resp.body.empty()) static_cast<void>(send_all(sock, resp.body));
}

std::vector<std::pair<std::string, std::string>> parse_env_lines(std::string_view text) {
    std::vector<std::pair<std::string, std::string>> out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const auto nl = text.find('\n', pos);
        auto line = text.substr(pos, nl == std::string_view::npos ? text.size() - pos : nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (!line.empty() && line.front() != '#') {
            const auto eq = line.find('=');
            if (eq != std::string_view::npos && eq > 0) {
                std::string k(line.substr(0, eq));
                while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
                const std::string v(line.substr(eq + 1));
                if (!k.empty()) out.emplace_back(std::move(k), v);
            }
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return out;
}

std::array<int, 3> parse_semver(std::string_view tag) {
    if (!tag.empty() && (tag.front() == 'v' || tag.front() == 'V')) tag.remove_prefix(1);
    std::array<int, 3> parts{0, 0, 0};
    std::size_t idx = 0;
    int cur = 0;
    bool have_digit = false;
    for (char c : tag) {
        if (c >= '0' && c <= '9') {
            cur = cur * 10 + (c - '0');
            have_digit = true;
        } else if (c == '.' && idx < 2) {
            parts[idx++] = cur;
            cur = 0;
            have_digit = false;
        } else {
            break;
        }
    }
    if (have_digit && idx < 3) parts[idx] = cur;
    return parts;
}

bool is_newer_version(std::string_view current, std::string_view latest) {
    if (latest.empty() || current == "dev") return false;
    const auto cur = parse_semver(current);
    const auto lat = parse_semver(latest);
    return lat > cur;
}

std::string extract_json_string_field(std::string_view json, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\"";
    const auto at = json.find(needle);
    if (at == std::string_view::npos) return {};
    std::size_t i = at + needle.size();
    while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) ++i;
    if (i >= json.size() || json[i] != ':') return {};
    ++i;
    while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) ++i;
    if (i >= json.size() || json[i] != '"') return {};
    ++i;
    std::string out;
    while (i < json.size() && json[i] != '"') {
        if (json[i] == '\\' && i + 1 < json.size()) {
            ++i;
            if (json[i] == '/' || json[i] == '"' || json[i] == '\\') out.push_back(json[i]);
            else out.push_back(json[i]);
        } else {
            out.push_back(json[i]);
        }
        ++i;
    }
    return out;
}

struct UpdateCheckResult {
    bool checked{};
    bool update_available{};
    std::string current;
    std::string latest;
    std::string url{"https://github.com/bojosos/transmute/releases"};
    std::string error;
    std::chrono::steady_clock::time_point fetched_at{};
};

UpdateCheckResult query_github_latest_release(std::string_view current_version) {
    UpdateCheckResult res;
    res.current = std::string(current_version);
    res.fetched_at = std::chrono::steady_clock::now();
    if (host::process::environment("ALCHEMY_NO_UPDATE_CHECK").value_or("") == "1" ||
        host::process::environment("ALCHEMY_GUI_CLOAK").value_or("") == "1") {
        res.error = "update check disabled in environment";
        return res;
    }
    const auto session = host::http::Session::open("Alchemy/" + res.current, host::http::Proxy{});
    if (!session) {
        res.error = "HTTP client unavailable";
        return res;
    }
    host::http::Target target;
    target.secure = true;
    target.host = "api.github.com";
    target.port = 443;
    target.method = "GET";
    target.path = "/repos/bojosos/transmute/releases/latest";

    const host::http::Headers headers{
        {"Accept", "application/vnd.github+json"},
        {"X-GitHub-Api-Version", "2022-11-28"},
    };
    auto trust = [](const std::vector<std::vector<std::uint8_t>>& chain) -> bool {
        if (chain.empty()) return false;
        const auto leaf = host::crypto::Certificate::parse(
            host::ConstBytes{reinterpret_cast<const std::byte*>(chain.front().data()), chain.front().size()});
        if (!leaf) return false;
        host::crypto::ChainRequest req;
        req.leaf = *leaf;
        for (std::size_t i = 1; i < chain.size(); ++i) {
            if (const auto inter = host::crypto::Certificate::parse(
                    host::ConstBytes{reinterpret_cast<const std::byte*>(chain[i].data()), chain[i].size()})) {
                req.intermediates.push_back(*inter);
            }
        }
        req.policies.push_back(host::crypto::ChainPolicy{true, true, "api.github.com"});
        const auto eval = host::crypto::evaluate_chain(req);
        return eval && eval->failure == host::crypto::ChainFailure::none;
    };

    auto req = host::http::Request::open(*session, target, headers, 5000, trust);
    const auto head = req.send({});
    if (!head) {
        res.error = "could not reach GitHub Releases";
        return res;
    }
    if (head->status == 404) {
        res.checked = true;
        res.latest = res.current;
        return res;
    }
    if (head->status != 200) {
        res.error = "GitHub API returned HTTP " + std::to_string(head->status);
        return res;
    }
    std::string body;
    std::array<std::byte, 4096> chunk{};
    while (body.size() < 256 * 1024) {
        const auto got = req.read(chunk);
        if (!got || *got == 0) break;
        body.append(reinterpret_cast<const char*>(chunk.data()), *got);
    }
    res.checked = true;
    res.latest = extract_json_string_field(body, "tag_name");
    if (const auto html_url = extract_json_string_field(body, "html_url"); !html_url.empty()) {
        res.url = html_url;
    }
    res.update_available = is_newer_version(res.current, res.latest);
    return res;
}

bool tool_present(const std::filesystem::path& exe_dir, std::initializer_list<const char*> names) {
    std::error_code ec;
    for (const char* name : names) {
        if (!exe_dir.empty()) {
            if (std::filesystem::is_regular_file(exe_dir / "tools" / name, ec)) return true;
            if (std::filesystem::is_regular_file(exe_dir / name, ec)) return true;
        }
        if (find_in_path(name)) return true;
    }
    return false;
}

bool msl_clang_present(const std::filesystem::path& exe_dir) {
    std::error_code ec;
    if (const auto env = host::process::environment("ALCHEMY_MSL_CLANG");
        env && !env->empty() && std::filesystem::is_regular_file(utf8_path(*env), ec)) {
        return true;
    }
#ifdef _WIN32
    constexpr const char* name = "clang.exe";
#else
    constexpr const char* name = "clang";
#endif
    if (!exe_dir.empty()) {
        for (const auto& cand : {exe_dir / name,
                                 exe_dir / "toolchain" / "bin" / name,
                                 exe_dir / "tools" / name,
                                 exe_dir / "runtimes" / "clang" / "bin" / name}) {
            if (std::filesystem::is_regular_file(cand, ec)) return true;
        }
    }
    if (const auto data = host::system::known_directory(host::system::Directory::data); data && !data->empty()) {
        const auto d = utf8_path(*data);
        if (std::filesystem::is_regular_file(d / "toolchain" / "bin" / name, ec) ||
            std::filesystem::is_regular_file(d / "tools" / name, ec)) {
            return true;
        }
    }
#ifdef _WIN32
    if (tool_present(exe_dir, {"clang.exe"})) return true;
    for (const char* fb : {
             "C:/Program Files/LLVM/bin/clang.exe",
             "C:/Program Files/Microsoft Visual Studio/2022/Enterprise/VC/Tools/Llvm/x64/bin/clang.exe",
             "C:/Program Files/Microsoft Visual Studio/2022/Professional/VC/Tools/Llvm/x64/bin/clang.exe",
             "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/Llvm/x64/bin/clang.exe",
             "C:/Program Files/Microsoft Visual Studio/2022/BuildTools/VC/Tools/Llvm/x64/bin/clang.exe"}) {
        if (std::filesystem::is_regular_file(utf8_path(fb), ec)) return true;
    }
#else
    if (tool_present(exe_dir, {"clang", "clang-21", "clang-20", "clang-19"})) return true;
    for (const char* fb : {"/usr/lib/llvm-21/bin/clang", "/usr/lib/llvm-20/bin/clang",
                           "/usr/lib/llvm-19/bin/clang", "/usr/bin/clang"}) {
        if (std::filesystem::is_regular_file(utf8_path(fb), ec)) return true;
    }
#endif
    return false;
}

} // namespace

struct UiServer::Impl {
    UiOptions options;
    std::string token;
    host::Handle listener{};
    std::uint16_t bound_port{};
    std::atomic<bool> stop_requested{false};
    std::atomic<int> active_clients{0};
    std::thread accept_thread;

    std::mutex mutex;
    std::filesystem::path active_root;
    std::vector<ManagedProcess> processes;
    std::uint64_t next_proc_id{1};
    std::optional<UpdateCheckResult> cached_update;

    explicit Impl(UiOptions opts) : options(std::move(opts)), token(generate_token()) {
        active_root = options.root.empty() ? default_alchemy_root() : options.root;
    }

    ~Impl() {
        stop();
        std::lock_guard lock(mutex);
        for (auto& p : processes) {
            if (p.handle) host::close(p.handle);
        }
    }

    void poll_processes_locked() {
        for (auto& p : processes) {
            if (!p.running || !p.handle) continue;
            if (const auto code = host::process::exit_code(p.handle)) {
                p.running = false;
                p.exit_code = *code;
            }
        }
    }

    std::vector<std::filesystem::path> effective_runtime_dirs(const std::filesystem::path& root) const {
        const auto env = apply_root_env(root, host::process::environment_block());
        return discover_runtime_directories(options.runtime_directories, root, env, options.allow_auto_runtime);
    }

    HttpResponse handle_request(const HttpRequest& req) {
        if (req.method == "POST") {
            const auto it = req.headers.find("x-alchemy-token");
            if (it == req.headers.end() || it->second != token) {
                return error_response(403, "Forbidden", "missing or invalid X-Alchemy-Token");
            }
        }

        if (req.method == "GET" && (req.path == "/" || req.path == "/index.html")) {
            std::string page;
            page.reserve(ui_detail::ui_html.size() + ui_detail::ui_html_script.size() +
                         ui_detail::ui_html_script_2.size() + ui_detail::ui_html_script_3.size() + 64);
            page.append(ui_detail::ui_html);
            page.append(ui_detail::ui_html_script);
            page.append(ui_detail::ui_html_script_2);
            page.append(ui_detail::ui_html_script_3);
            const std::string_view marker = "__ALCHEMY_TOKEN__";
            if (const auto pos = page.find(marker); pos != std::string::npos) {
                page.replace(pos, marker.size(), token);
            }
            HttpResponse r;
            r.content_type = "text/html; charset=utf-8";
            r.body.assign(page.begin(), page.end());
            return r;
        }

        if (req.method == "GET" && req.path == "/api/status") {
            std::filesystem::path root;
            std::size_t running_count = 0;
            {
                std::lock_guard lock(mutex);
                poll_processes_locked();
                root = active_root;
                for (const auto& p : processes) if (p.running) ++running_count;
            }
            std::error_code ec;
            const bool init = std::filesystem::is_regular_file(root / std::filesystem::path(alchemy_root_marker), ec);
            const auto rts = effective_runtime_dirs(root);
            const auto packs = inspect_runtime_directories(rts);
            std::size_t valid_packs = 0;
            for (const auto& pk : packs) if (pk.valid) ++valid_packs;
            bool has_swift = false;
            if (const auto* swift_id = runtime_library_identity("/usr/lib/swift/libswiftCore.dylib")) {
                has_swift = !find_runtime_library(*swift_id, rts).empty();
            }
            const auto self_exe = host::process::image_path(host::process::current_pid());
            const auto exe_dir = self_exe ? utf8_path(*self_exe).parent_path() : std::filesystem::path{};
#ifdef _WIN32
            constexpr const char* host_name = "Windows x64";
            const bool has_7z = tool_present(exe_dir, {"7z.exe", "7zz.exe", "7za.exe"}) ||
                                std::filesystem::is_regular_file("C:\\Program Files\\7-Zip\\7z.exe", ec);
            const bool has_m2v = std::filesystem::is_regular_file(exe_dir / "m2v_capi.dll", ec);
#else
            constexpr const char* host_name = "Linux x64";
            const bool has_7z = tool_present(exe_dir, {"7zz", "7z", "7za"});
            const bool has_m2v = std::filesystem::is_regular_file(exe_dir / "libm2v_capi.so", ec);
#endif
            const bool has_clang = msl_clang_present(exe_dir);
#ifndef ALCHEMY_VERSION_STRING
#define ALCHEMY_VERSION_STRING "dev"
#endif
            std::ostringstream js;
            js << "{\"root\":" << json_escape(path_utf8(root))
               << ",\"initialized\":" << (init ? "true" : "false")
               << ",\"host\":" << json_escape(host_name)
               << ",\"version\":" << json_escape(ALCHEMY_VERSION_STRING)
               << ",\"desktop\":" << (options.exit_on_close ? "true" : "false")
               << ",\"initial_install_path\":" << json_escape(options.initial_install_path)
               << ",\"runtime_dirs\":" << rts.size()
               << ",\"valid_runtime_packs\":" << valid_packs
               << ",\"has_swift\":" << (has_swift ? "true" : "false")
               << ",\"has_m2v\":" << (has_m2v ? "true" : "false")
               << ",\"has_7z\":" << (has_7z ? "true" : "false")
               << ",\"has_clang\":" << (has_clang ? "true" : "false")
               << ",\"running_count\":" << running_count << "}";
            return json_response(js.str());
        }

        if (req.method == "GET" && req.path == "/api/apps") {
            std::filesystem::path root;
            {
                std::lock_guard lock(mutex);
                root = active_root;
            }
            std::vector<InstalledApp> apps;
            try { apps = list_installed_apps(root); } catch (const std::exception&) {}
            std::ostringstream js;
            js << "{\"apps\":[";
            for (std::size_t i = 0; i < apps.size(); ++i) {
                if (i) js << ',';
                const auto& a = apps[i];
                const auto recipe = match_app_recipe(a.identifier, a.bundle_name, a.display_name);
                const auto prof = read_app_profile(root, a.bundle_name);
                const bool has_sc = has_app_shortcut(root, a.bundle_name);
                js << "{\"bundle_name\":" << json_escape(a.bundle_name)
                   << ",\"display_name\":" << json_escape(a.display_name)
                   << ",\"identifier\":" << json_escape(a.identifier)
                   << ",\"version\":" << json_escape(a.version)
                   << ",\"executable\":" << json_escape(a.executable)
                   << ",\"guest_path\":" << json_escape(a.guest_path)
                   << ",\"link_count\":" << a.link_count
                   << ",\"has_shortcut\":" << (has_sc ? "true" : "false")
                   << ",\"recipe\":";
                if (recipe) {
                    js << "{\"id\":" << json_escape(recipe->id)
                       << ",\"name\":" << json_escape(recipe->name)
                       << ",\"tier\":" << json_escape(recipe->tier)
                       << ",\"recommended_preset\":" << json_escape(recipe->recommended_preset)
                       << ",\"notes\":" << json_escape(recipe->notes)
                       << ",\"requires_swift\":" << (recipe->requires_swift ? "true" : "false") << "}";
                } else {
                    js << "null";
                }
                std::string env_text;
                for (const auto& [ek, ev] : prof.env) {
                    if (!env_text.empty()) env_text.push_back('\n');
                    env_text += ek + "=" + ev;
                }
                js << ",\"profile\":{\"preset\":" << json_escape(prof.preset)
                   << ",\"args\":" << json_escape(prof.args)
                   << ",\"env_text\":" << json_escape(env_text)
                   << ",\"use_recipe\":" << (prof.use_recipe ? "true" : "false")
                   << ",\"customized\":" << (prof.customized ? "true" : "false") << "}}";
            }
            js << "]}";
            return json_response(js.str());
        }

        if (req.method == "POST" && req.path == "/api/profile") {
            const auto body = parse_flat_json(std::string_view(reinterpret_cast<const char*>(req.body.data()), req.body.size()));
            if (!body.contains("app") || body.at("app").str.empty()) return error_response(400, "Bad Request", "missing app");
            std::filesystem::path root;
            {
                std::lock_guard lock(mutex);
                root = active_root;
            }
            try {
                const auto app = resolve_installed_app(root, body.at("app").str);
                if (body.contains("reset") && body.at("reset").boolean) {
                    static_cast<void>(reset_app_profile(root, app.bundle_name));
                    return json_response("{\"ok\":true,\"reset\":true}");
                }
                AppProfile prof = read_app_profile(root, app.bundle_name);
                if (body.contains("preset")) prof.preset = body.at("preset").str;
                if (body.contains("args")) prof.args = body.at("args").str;
                if (body.contains("env_text")) prof.env = parse_env_lines(body.at("env_text").str);
                if (body.contains("use_recipe") && body.at("use_recipe").is_bool) prof.use_recipe = body.at("use_recipe").boolean;
                write_app_profile(root, app.bundle_name, prof);
                return json_response("{\"ok\":true}");
            } catch (const std::exception& e) {
                return error_response(400, "Bad Request", e.what());
            }
        }

        if (req.method == "POST" && req.path == "/api/browse") {
            const auto body = parse_flat_json(std::string_view(reinterpret_cast<const char*>(req.body.data()), req.body.size()));
            const std::string mode = body.contains("mode") ? body.at("mode").str : "package";
            host::desktop::BrowseRequest breq;
            if (body.contains("initial_dir")) breq.initial_directory = body.at("initial_dir").str;
            if (mode == "folder" || mode == "bottle") {
                breq.kind = host::desktop::BrowseKind::folder;
                breq.title = "Select Alchemy Bottle Directory";
            } else if (mode == "app") {
                breq.kind = host::desktop::BrowseKind::folder;
                breq.title = "Select Extracted macOS .app Bundle Folder";
            } else {
                breq.kind = host::desktop::BrowseKind::file;
                breq.title = "Select macOS Package (.dmg, .zip, .pkg)";
                breq.filters = {
                    {"macOS Packages (*.dmg;*.zip;*.pkg)", "*.dmg;*.zip;*.pkg"},
                    {"All Files (*.*)", "*.*"},
                };
            }
            const auto picked = host::desktop::browse_path(breq);
            if (!picked) {
                if (picked.error() == host::Error::unsupported)
                    return error_response(501, "Not Implemented", "native file picker unavailable in this environment");
                return error_response(500, "Internal Server Error", "file dialog failed");
            }
            if (!*picked) return json_response("{\"cancelled\":true}");
            return json_response("{\"cancelled\":false,\"path\":" + json_escape(**picked) + "}");
        }

        if (req.method == "POST" && req.path == "/api/shortcut") {
            const auto body = parse_flat_json(std::string_view(reinterpret_cast<const char*>(req.body.data()), req.body.size()));
            if (!body.contains("app") || body.at("app").str.empty()) return error_response(400, "Bad Request", "missing app");
            std::filesystem::path root;
            {
                std::lock_guard lock(mutex);
                root = active_root;
            }
            try {
                const auto app = resolve_installed_app(root, body.at("app").str);
                std::ostringstream log;
                const auto created = create_app_shortcut(root, app, log);
                if (!created) return error_response(501, "Not Implemented", "desktop shortcuts are unavailable on this host");
                return json_response("{\"ok\":true,\"shortcut\":" + json_escape(path_utf8(*created)) + "}");
            } catch (const std::exception& e) {
                return error_response(400, "Bad Request", e.what());
            }
        }

        if (req.method == "GET" && req.path == "/api/updates") {
            const auto q = parse_query(req.query);
            const bool force = q.contains("force") && q.at("force") == "1";
#ifndef ALCHEMY_VERSION_STRING
#define ALCHEMY_VERSION_STRING "dev"
#endif
            UpdateCheckResult res;
            bool need_fetch = true;
            {
                std::lock_guard lock(mutex);
                if (!force && cached_update &&
                    (std::chrono::steady_clock::now() - cached_update->fetched_at) < std::chrono::minutes(15)) {
                    res = *cached_update;
                    need_fetch = false;
                }
            }
            if (need_fetch) {
                res = query_github_latest_release(ALCHEMY_VERSION_STRING);
                std::lock_guard lock(mutex);
                cached_update = res;
            }
            std::ostringstream js;
            js << "{\"checked\":" << (res.checked ? "true" : "false")
               << ",\"update_available\":" << (res.update_available ? "true" : "false")
               << ",\"current\":" << json_escape(res.current)
               << ",\"latest\":" << json_escape(res.latest)
               << ",\"url\":" << json_escape(res.url)
               << ",\"error\":" << json_escape(res.error) << "}";
            return json_response(js.str());
        }

        if (req.method == "GET" && req.path == "/api/diagnostics") {
            const auto q = parse_query(req.query);
            const std::string app_query = q.contains("app") ? q.at("app") : "";
            std::filesystem::path root;
            std::vector<ManagedProcess> proc_snapshot;
            {
                std::lock_guard lock(mutex);
                poll_processes_locked();
                root = active_root;
                proc_snapshot = processes;
            }
            const auto self_exe = host::process::image_path(host::process::current_pid());
            const auto exe_dir = self_exe ? utf8_path(*self_exe).parent_path() : std::filesystem::path{};
            const auto rts = effective_runtime_dirs(root);
            std::ostringstream out;
            std::error_code diag_ec;
#ifdef _WIN32
            constexpr const char* host_os = "Windows x64";
            const bool has_7z = tool_present(exe_dir, {"7z.exe", "7zz.exe", "7za.exe"}) ||
                                std::filesystem::is_regular_file("C:\\Program Files\\7-Zip\\7z.exe", diag_ec);
            const bool has_m2v = std::filesystem::is_regular_file(exe_dir / "m2v_capi.dll", diag_ec);
#else
            constexpr const char* host_os = "Linux x64";
            const bool has_7z = tool_present(exe_dir, {"7zz", "7z", "7za"});
            const bool has_m2v = std::filesystem::is_regular_file(exe_dir / "libm2v_capi.so", diag_ec);
#endif
            const bool has_clang = msl_clang_present(exe_dir);
#ifndef ALCHEMY_VERSION_STRING
#define ALCHEMY_VERSION_STRING "dev"
#endif
            out << "=== Alchemy Diagnostics Report ===\n";
            out << "Version: " << ALCHEMY_VERSION_STRING << "\n";
            out << "Host OS: " << host_os << "\n";
            if (const auto mem = host::system::memory()) {
                out << "Host RAM: " << (mem->physical / (1024ULL * 1024ULL)) << " MiB total, "
                    << (mem->available / (1024ULL * 1024ULL)) << " MiB available\n";
            }
            out << "Binary: " << (self_exe ? *self_exe : "<unknown>") << "\n";
            out << "Bottle root: " << path_utf8(root) << "\n";
            out << "Tools: 7-Zip=" << (has_7z ? "available" : "missing")
                << ", m2v_capi=" << (has_m2v ? "bundled" : "not-adjacent")
                << ", runtime-msl-clang=" << (has_clang ? "available" : "missing") << "\n";
            bool has_swift = false;
            if (const auto* swift_id = runtime_library_identity("/usr/lib/swift/libswiftCore.dylib")) {
                has_swift = !find_runtime_library(*swift_id, rts).empty();
            }
            const auto packs = inspect_runtime_directories(rts);
            out << "Runtime packs (" << packs.size() << "):\n";
            for (const auto& pk : packs) {
                out << "  - " << path_utf8(pk.directory) << " [" << (pk.valid ? "valid" : "invalid: " + pk.error)
                    << ", " << pk.libraries.size() << " libs]\n";
            }
            out << "Swift runtime pack: " << (has_swift ? "present (verified)" : "not detected") << "\n";

            if (!app_query.empty()) {
                out << "\n=== Selected Application ===\n";
                try {
                    configure_alchemy_root(root);
                    const auto app = resolve_installed_app(root, app_query);
                    out << "Bundle: " << app.bundle_name << " (" << app.display_name << ")\n";
                    out << "Identifier: " << app.identifier << "  Version: " << app.version << "\n";
                    if (const auto recipe = match_app_recipe(app.identifier, app.bundle_name, app.display_name)) {
                        out << "Matched Recipe: " << recipe->id << " [" << recipe->tier << "] - " << recipe->notes << "\n";
                    }
                    const auto prof = read_app_profile(root, app.bundle_name);
                    out << "Saved Profile: preset=" << prof.preset << ", use_recipe=" << (prof.use_recipe ? "true" : "false")
                        << ", args=\"" << prof.args << "\"\n";
                    auto target = app.path;
                    auto env = apply_root_env(root, host::process::environment_block());
                    if (auto resolved = resolve_shebang_launcher(target, {}, env)) target = std::move(resolved->host_path);
                    RunOptions ropt;
                    ropt.runtime_directories = rts;
                    out << "\n=== Doctor Inspection ===\n";
                    static_cast<void>(inspect_program(target, ropt, true, true, true, out));
                    out << "\n";
                } catch (const std::exception& e) {
                    out << "Inspection error: " << e.what() << "\n";
                }
            }

            if (!proc_snapshot.empty()) {
                out << "\n=== Recent Session Launches ===\n";
                for (const auto& p : proc_snapshot) {
                    if (!app_query.empty() && p.bundle_name != app_query) continue;
                    out << "[" << p.id << "] " << p.bundle_name << " PID=" << p.pid
                        << (p.running ? " (running)" : " (exited " + std::to_string(p.exit_code) + ")") << "\n";
                    std::ifstream in(p.log_path, std::ios::binary);
                    if (in) {
                        in.seekg(0, std::ios::end);
                        const auto len = in.tellg();
                        constexpr std::streamoff tail = 8 * 1024;
                        if (len > tail) in.seekg(len - tail);
                        else in.seekg(0);
                        std::ostringstream ss;
                        ss << in.rdbuf();
                        out << ss.str() << "\n";
                    }
                }
            }
            const std::string report = out.str();
            HttpResponse r;
            r.content_type = "text/plain; charset=utf-8";
            r.content_disposition = "attachment; filename=\"alchemy-diagnostics.txt\"";
            r.body.assign(report.begin(), report.end());
            return r;
        }

        if (req.method == "GET" && req.path == "/api/icon") {
            const auto q = parse_query(req.query);
            const auto it = q.find("app");
            if (it == q.end() || it->second.empty()) return error_response(400, "Bad Request", "missing app");
            std::filesystem::path root;
            {
                std::lock_guard lock(mutex);
                root = active_root;
            }
            try {
                const auto app = resolve_installed_app(root, it->second);
                const auto png = extract_bundle_icon_png(app.path);
                if (!png || png->empty()) return error_response(404, "Not Found", "no icon");
                HttpResponse r;
                r.content_type = "image/png";
                r.body = *png;
                return r;
            } catch (const std::exception&) {
                return error_response(404, "Not Found", "app not found");
            }
        }

        if (req.method == "GET" && req.path == "/api/env") {
            std::filesystem::path root;
            {
                std::lock_guard lock(mutex);
                root = active_root;
            }
            std::vector<std::pair<std::string, std::string>> entries;
            try { entries = read_root_env(root); } catch (const std::exception&) {}
            std::ostringstream js;
            js << "{\"entries\":[";
            for (std::size_t i = 0; i < entries.size(); ++i) {
                if (i) js << ',';
                js << "{\"key\":" << json_escape(entries[i].first) << ",\"value\":" << json_escape(entries[i].second) << "}";
            }
            js << "]}";
            return json_response(js.str());
        }

        if (req.method == "POST" && req.path == "/api/env") {
            const auto body = parse_flat_json(std::string_view(reinterpret_cast<const char*>(req.body.data()), req.body.size()));
            const std::string action = body.contains("action") ? body.at("action").str : "";
            const std::string key = body.contains("key") ? body.at("key").str : "";
            const std::string value = body.contains("value") ? body.at("value").str : "";
            if (key.empty()) return error_response(400, "Bad Request", "missing key");
            std::filesystem::path root;
            {
                std::lock_guard lock(mutex);
                root = active_root;
            }
            try {
                if (action == "unset") static_cast<void>(unset_root_env(root, key));
                else set_root_env(root, key, value);
                return json_response("{\"ok\":true}");
            } catch (const std::exception& e) {
                return error_response(400, "Bad Request", e.what());
            }
        }

        if (req.method == "GET" && req.path == "/api/doctor") {
            const auto q = parse_query(req.query);
            const auto it = q.find("app");
            if (it == q.end() || it->second.empty()) return error_response(400, "Bad Request", "missing app");
            std::filesystem::path root;
            {
                std::lock_guard lock(mutex);
                root = active_root;
            }
            try {
                configure_alchemy_root(root);
                const auto app = resolve_installed_app(root, it->second);
                auto target = app.path;
                auto env = apply_root_env(root, host::process::environment_block());
                if (auto resolved = resolve_shebang_launcher(target, {}, env)) target = std::move(resolved->host_path);
                RunOptions run_opts;
                run_opts.runtime_directories = effective_runtime_dirs(root);
                std::ostringstream report;
                static_cast<void>(inspect_program(target, run_opts, true, true, true, report));
                return json_response(report.str());
            } catch (const std::exception& e) {
                return error_response(500, "Internal Server Error", e.what());
            }
        }

        if (req.method == "POST" && req.path == "/api/root") {
            const auto body = parse_flat_json(std::string_view(reinterpret_cast<const char*>(req.body.data()), req.body.size()));
            if (!body.contains("root") || body.at("root").str.empty()) return error_response(400, "Bad Request", "missing root");
            const auto next = utf8_path(body.at("root").str);
            const bool create = body.contains("create") && body.at("create").boolean;
            try {
                std::error_code ec;
                if (!std::filesystem::is_regular_file(next / std::filesystem::path(alchemy_root_marker), ec)) {
                    if (create) create_alchemy_root(next);
                    else return error_response(400, "Bad Request", "directory is not an Alchemy root");
                }
                {
                    std::lock_guard lock(mutex);
                    active_root = std::filesystem::weakly_canonical(next, ec);
                    if (ec) active_root = next;
                }
                remember_ui_root(next);
                return json_response("{\"ok\":true}");
            } catch (const std::exception& e) {
                return error_response(400, "Bad Request", e.what());
            }
        }

        if (req.method == "POST" && req.path == "/api/install") {
            const auto body = parse_flat_json(std::string_view(reinterpret_cast<const char*>(req.body.data()), req.body.size()));
            if (!body.contains("path") || body.at("path").str.empty()) return error_response(400, "Bad Request", "missing path");
            std::filesystem::path root;
            {
                std::lock_guard lock(mutex);
                root = active_root;
            }
            try {
                InstallOptions iopt;
                iopt.source = utf8_path(body.at("path").str);
                iopt.root = root;
                iopt.replace = !body.contains("replace") || body.at("replace").boolean;
                iopt.create_desktop_shortcut = body.contains("shortcut") && body.at("shortcut").boolean;
                std::ostringstream log;
                const auto res = install_package(iopt, log);
                std::ostringstream js;
                js << "{\"ok\":true,\"destination\":" << json_escape(path_utf8(res.destination))
                   << ",\"files\":" << res.files << ",\"links\":" << res.links.size()
                   << ",\"log\":" << json_escape(log.str()) << "}";
                return json_response(js.str());
            } catch (const std::exception& e) {
                return error_response(400, "Bad Request", e.what());
            }
        }

        if (req.method == "POST" && req.path == "/api/upload") {
            const auto q = parse_query(req.query);
            const std::string fname = sanitize_filename(q.contains("filename") ? q.at("filename") : "package.zip");
            if (req.body.empty()) return error_response(400, "Bad Request", "empty package upload");
            std::filesystem::path root;
            {
                std::lock_guard lock(mutex);
                root = active_root;
            }
            std::error_code ec;
            const auto staging_dir = root / ".alchemy" / "uploads";
            std::filesystem::create_directories(staging_dir, ec);
            const auto temp_pkg = staging_dir / utf8_path(fname);
            {
                std::ofstream out(temp_pkg, std::ios::binary | std::ios::trunc);
                if (!out) return error_response(500, "Internal Server Error", "unable to stage upload");
                out.write(reinterpret_cast<const char*>(req.body.data()), static_cast<std::streamsize>(req.body.size()));
            }
            try {
                InstallOptions iopt;
                iopt.source = temp_pkg;
                iopt.root = root;
                iopt.replace = !q.contains("replace") || q.at("replace") != "0";
                std::ostringstream log;
                const auto res = install_package(iopt, log);
                std::filesystem::remove(temp_pkg, ec);
                std::ostringstream js;
                js << "{\"ok\":true,\"destination\":" << json_escape(path_utf8(res.destination))
                   << ",\"files\":" << res.files << ",\"links\":" << res.links.size()
                   << ",\"log\":" << json_escape(log.str()) << "}";
                return json_response(js.str());
            } catch (const std::exception& e) {
                std::filesystem::remove(temp_pkg, ec);
                return error_response(400, "Bad Request", e.what());
            }
        }

        if (req.method == "POST" && req.path == "/api/uninstall") {
            const auto body = parse_flat_json(std::string_view(reinterpret_cast<const char*>(req.body.data()), req.body.size()));
            if (!body.contains("app") || body.at("app").str.empty()) return error_response(400, "Bad Request", "missing app");
            std::filesystem::path root;
            {
                std::lock_guard lock(mutex);
                root = active_root;
            }
            try {
                std::ostringstream log;
                uninstall_app(root, body.at("app").str, log);
                return json_response("{\"ok\":true,\"log\":" + json_escape(log.str()) + "}");
            } catch (const std::exception& e) {
                return error_response(400, "Bad Request", e.what());
            }
        }

        if (req.method == "POST" && req.path == "/api/launch") {
            const auto body = parse_flat_json(std::string_view(reinterpret_cast<const char*>(req.body.data()), req.body.size()));
            if (!body.contains("app") || body.at("app").str.empty()) return error_response(400, "Bad Request", "missing app");
            const std::optional<std::string_view> preset_override =
                (body.contains("preset") && !body.at("preset").str.empty())
                    ? std::optional<std::string_view>(body.at("preset").str)
                    : std::nullopt;
            const std::optional<std::string_view> args_override =
                body.contains("args") ? std::optional<std::string_view>(body.at("args").str) : std::nullopt;

            std::filesystem::path root;
            std::string proc_id;
            {
                std::lock_guard lock(mutex);
                root = active_root;
                proc_id = "proc-" + std::to_string(next_proc_id++);
            }
            try {
                const auto app = resolve_installed_app(root, body.at("app").str);
                const auto eff = resolve_effective_launch(root, app, preset_override, args_override);
                const auto self_exe = host::process::image_path(host::process::current_pid());
                if (!self_exe) return error_response(500, "Internal Server Error", "unable to locate alchemy binary");

                std::error_code ec;
                const auto logs_dir = root / ".alchemy" / "logs";
                std::filesystem::create_directories(logs_dir, ec);
                const auto log_path = logs_dir / (proc_id + ".log");

                const auto log_file = host::files::open(path_utf8(log_path), host::files::Access::write,
                                                        host::files::Create::create_or_truncate, host::files::open_append);
                host::Handle inh_out{}, inh_err{};
                if (log_file) {
                    if (const auto dup1 = host::process::inheritable(*log_file)) inh_out = *dup1;
                    if (const auto dup2 = host::process::inheritable(*log_file)) inh_err = *dup2;
                }

                host::process::Spawn sp;
                sp.program = *self_exe;
                sp.arguments = {"run", "--no-profile", "--root", path_utf8(root)};
                for (const auto& rt : effective_runtime_dirs(root)) {
                    sp.arguments.push_back("--runtime-dir");
                    sp.arguments.push_back(path_utf8(rt));
                }
                sp.arguments.push_back(app.bundle_name);
                for (const auto& a : eff.arguments) sp.arguments.push_back(a);
                sp.standard_output = inh_out;
                sp.standard_error = inh_err;
                sp.end_with_parent = true;

                std::vector<std::pair<std::string, std::optional<std::string>>> prev_env;
                host::Result<host::process::Child> spawned(host::Error::other);
                {
                    std::lock_guard lock(mutex);
                    for (const auto& [ek, ev] : eff.env) {
                        prev_env.emplace_back(ek, host::process::environment(ek));
                        static_cast<void>(host::process::set_environment(ek, std::string_view(ev)));
                    }
                    spawned = host::process::spawn(sp);
                    for (auto it = prev_env.rbegin(); it != prev_env.rend(); ++it) {
                        static_cast<void>(host::process::set_environment(
                            it->first, it->second ? std::optional<std::string_view>(*it->second) : std::nullopt));
                    }
                }
                if (inh_out) host::close(inh_out);
                if (inh_err) host::close(inh_err);
                if (log_file) host::close(*log_file);

                if (!spawned) return error_response(500, "Internal Server Error", "failed to spawn app process");
                host::close(spawned->thread);
                const auto pid = spawned->pid;
                {
                    std::lock_guard lock(mutex);
                    processes.push_back({proc_id, app.bundle_name, app.display_name, pid, spawned->process, log_path, true, 0});
                }
                return json_response("{\"ok\":true,\"id\":" + json_escape(proc_id) + ",\"pid\":" + std::to_string(pid) + "}");
            } catch (const std::exception& e) {
                return error_response(400, "Bad Request", e.what());
            }
        }

        if (req.method == "GET" && req.path == "/api/processes") {
            std::lock_guard lock(mutex);
            poll_processes_locked();
            std::ostringstream js;
            js << "{\"processes\":[";
            for (std::size_t i = 0; i < processes.size(); ++i) {
                if (i) js << ',';
                const auto& p = processes[i];
                js << "{\"id\":" << json_escape(p.id)
                   << ",\"bundle_name\":" << json_escape(p.bundle_name)
                   << ",\"display_name\":" << json_escape(p.display_name)
                   << ",\"pid\":" << p.pid
                   << ",\"running\":" << (p.running ? "true" : "false")
                   << ",\"exit_code\":" << p.exit_code << "}";
            }
            js << "]}";
            return json_response(js.str());
        }

        if (req.method == "GET" && req.path == "/api/logs") {
            const auto q = parse_query(req.query);
            const auto it = q.find("id");
            if (it == q.end()) return error_response(400, "Bad Request", "missing id");
            std::filesystem::path log_path;
            {
                std::lock_guard lock(mutex);
                for (const auto& p : processes) {
                    if (p.id == it->second) { log_path = p.log_path; break; }
                }
            }
            if (log_path.empty()) return error_response(404, "Not Found", "unknown process id");
            std::ifstream in(log_path, std::ios::binary);
            std::string content;
            if (in) {
                in.seekg(0, std::ios::end);
                const auto len = in.tellg();
                constexpr std::streamoff max_tail = 64 * 1024;
                if (len > max_tail) in.seekg(len - max_tail);
                else in.seekg(0);
                std::ostringstream ss;
                ss << in.rdbuf();
                content = ss.str();
            }
            return json_response("{\"log\":" + json_escape(content) + "}");
        }

        if (req.method == "POST" && req.path == "/api/stop") {
            const auto body = parse_flat_json(std::string_view(reinterpret_cast<const char*>(req.body.data()), req.body.size()));
            if (!body.contains("id")) return error_response(400, "Bad Request", "missing id");
            std::lock_guard lock(mutex);
            for (auto& p : processes) {
                if (p.id == body.at("id").str && p.running && p.handle) {
                    static_cast<void>(host::process::terminate(p.handle, 1));
                    p.running = false;
                    p.exit_code = 1;
                    return json_response("{\"ok\":true}");
                }
            }
            return error_response(404, "Not Found", "running process not found");
        }

        if (req.method == "POST" && req.path == "/api/quit") {
            stop_requested.store(true);
            return json_response("{\"ok\":true}");
        }

        return error_response(404, "Not Found", "unknown endpoint");
    }

    void serve_client(host::Handle client) {
        static_cast<void>(host::net::set_blocking(client, true));
        if (const auto req = read_http_request(client)) {
            write_http_response(client, handle_request(*req));
        }
        host::net::close_socket(client);
        active_clients.fetch_sub(1);
    }

    void start() {
        if (const auto init = host::net::initialize(); !init)
            throw std::runtime_error("alchemy ui: network stack unavailable");
        const auto sock = host::net::open_socket(host::net::Family::ipv4, host::net::SocketType::stream);
        if (!sock) throw std::runtime_error("alchemy ui: failed to open loopback socket");
        listener = *sock;
        static_cast<void>(host::net::set_option(listener, host::net::Option::reuse_address, 1));
        const auto addr = host::net::Address::ipv4({127, 0, 0, 1}, options.port);
        if (const auto b = host::net::bind(listener, addr); !b) {
            host::net::close_socket(listener);
            listener = {};
            throw std::runtime_error("alchemy ui: failed to bind 127.0.0.1:" + std::to_string(options.port));
        }
        if (const auto l = host::net::listen(listener, 32); !l) {
            host::net::close_socket(listener);
            listener = {};
            throw std::runtime_error("alchemy ui: listen failed");
        }
        const auto local = host::net::local_address(listener);
        bound_port = local ? local->port : options.port;
        stop_requested.store(false);
        accept_thread = std::thread([this] {
            while (!stop_requested.load()) {
                const auto rdy = host::net::ready(listener, host::net::ready_readable, 100'000'000ULL);
                if (!rdy || (*rdy & host::net::ready_readable) == 0) continue;
                const auto accepted = host::net::accept(listener);
                if (!accepted) continue;
                active_clients.fetch_add(1);
                std::thread(&Impl::serve_client, this, accepted->socket).detach();
            }
        });
    }

    void stop() {
        stop_requested.store(true);
        if (accept_thread.joinable()) accept_thread.join();
        for (int wait = 0; wait < 200 && active_clients.load() > 0; ++wait) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (listener) {
            host::net::close_socket(listener);
            listener = {};
        }
    }
};

UiServer::UiServer(UiOptions options) : impl_(std::make_unique<Impl>(std::move(options))) {}
UiServer::~UiServer() = default;
void UiServer::start() { impl_->start(); }
void UiServer::stop() { impl_->stop(); }
void UiServer::run_forever() {
    while (!impl_->stop_requested.load()) std::this_thread::sleep_for(std::chrono::milliseconds(150));
}
std::uint16_t UiServer::port() const noexcept { return impl_->bound_port; }
std::string UiServer::url() const { return "http://127.0.0.1:" + std::to_string(impl_->bound_port) + "/"; }
const std::string& UiServer::token() const noexcept { return impl_->token; }

int run_ui_command(const UiOptions& options) {
    UiServer server(options);
    server.start();
    const auto root_used = options.root.empty() ? default_alchemy_root() : options.root;
    remember_ui_root(root_used);
    const auto u = server.url();
    std::cout << "Alchemy Desktop UI: " << u << "\n"
              << "Bottle root: " << path_utf8(root_used) << "\n"
              << "Press Ctrl+C to stop.\n" << std::flush;
    const bool no_browser_env = host::process::environment("ALCHEMY_UI_NO_BROWSER").value_or("") == "1";
    std::optional<host::Handle> browser_handle;
    if (options.open_browser && !no_browser_env) {
        browser_handle = open_desktop_window(u, options.exit_on_close);
    }
    std::thread watcher;
    std::atomic<bool> watcher_stop{false};
    if (options.exit_on_close && browser_handle && *browser_handle) {
        const auto handle = *browser_handle;
        const auto started = std::chrono::steady_clock::now();
        watcher = std::thread([&server, &watcher_stop, handle, started] {
            while (!watcher_stop.load()) {
                if (const auto code = host::process::exit_code(handle); code || code.error() != host::Error::busy) {
                    const auto lived = std::chrono::steady_clock::now() - started;
                    // If the browser stayed open for >= 1.5s, closing it ends the desktop app cleanly.
                    // (If it exited immediately, Chromium handed off to an already-open window.)
                    if (lived >= std::chrono::milliseconds(1500)) {
                        server.stop();
                    }
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        });
    }
    server.run_forever();
    watcher_stop.store(true);
    if (watcher.joinable()) watcher.join();
    if (browser_handle && *browser_handle) host::close(*browser_handle);
    return 0;
}

} // namespace alchemy
