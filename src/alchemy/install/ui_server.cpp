#include "alchemy/ui_server.hpp"
#include "alchemy/alchemy_root.hpp"
#include "alchemy/host/files.hpp"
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

std::vector<std::string> split_cli_args(std::string_view text) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        if (i >= text.size()) break;
        std::string cur;
        while (i < text.size() && text[i] != ' ' && text[i] != '\t') {
            if (text[i] == '"' || text[i] == '\'') {
                const char q = text[i++];
                while (i < text.size() && text[i] != q) {
                    if (q == '"' && text[i] == '\\' && i + 1 < text.size()) ++i;
                    cur.push_back(text[i++]);
                }
                if (i < text.size()) ++i;
            } else {
                cur.push_back(text[i++]);
            }
        }
        if (!cur.empty()) out.push_back(std::move(cur));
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
        << "Content-Type: " << resp.content_type << "\r\n"
        << "Content-Length: " << resp.body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "X-Content-Type-Options: nosniff\r\n"
        << "Connection: close\r\n\r\n";
    const auto h = hdr.str();
    if (!send_all(sock, std::span(reinterpret_cast<const std::uint8_t*>(h.data()), h.size()))) return;
    if (!resp.body.empty()) static_cast<void>(send_all(sock, resp.body));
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
            page.reserve(ui_detail::ui_html.size() + ui_detail::ui_html_script.size() + ui_detail::ui_html_script_2.size() + 64);
            page.append(ui_detail::ui_html);
            page.append(ui_detail::ui_html_script);
            page.append(ui_detail::ui_html_script_2);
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
#ifdef _WIN32
            constexpr const char* host_name = "Windows x64";
#else
            constexpr const char* host_name = "Linux x64";
#endif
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
                js << "{\"bundle_name\":" << json_escape(a.bundle_name)
                   << ",\"display_name\":" << json_escape(a.display_name)
                   << ",\"identifier\":" << json_escape(a.identifier)
                   << ",\"version\":" << json_escape(a.version)
                   << ",\"executable\":" << json_escape(a.executable)
                   << ",\"guest_path\":" << json_escape(a.guest_path)
                   << ",\"link_count\":" << a.link_count << "}";
            }
            js << "]}";
            return json_response(js.str());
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
            const std::string preset = body.contains("preset") ? body.at("preset").str : "auto";
            const auto extra = body.contains("args") ? split_cli_args(body.at("args").str) : std::vector<std::string>{};

            std::filesystem::path root;
            std::string proc_id;
            {
                std::lock_guard lock(mutex);
                root = active_root;
                proc_id = "proc-" + std::to_string(next_proc_id++);
            }
            try {
                const auto app = resolve_installed_app(root, body.at("app").str);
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
                sp.arguments = {"run", "--root", path_utf8(root)};
                for (const auto& rt : effective_runtime_dirs(root)) {
                    sp.arguments.push_back("--runtime-dir");
                    sp.arguments.push_back(path_utf8(rt));
                }
                sp.arguments.push_back(app.bundle_name);
                for (const auto& a : extra) sp.arguments.push_back(a);
                if (extra.empty()) {
                    const auto lower = ascii_lower(app.bundle_name);
                    if (preset == "vulkan") {
                        if (lower.find("godot") != std::string::npos) {
                            sp.arguments.push_back("--rendering-driver");
                            sp.arguments.push_back("metal");
                        } else if (lower.find("ppsspp") != std::string::npos) {
                            sp.arguments.push_back("--graphics=vulkan");
                        }
                    } else if (preset == "opengl" && lower.find("supertux") != std::string::npos) {
                        sp.arguments.push_back("--renderer");
                        sp.arguments.push_back("opengl");
                    }
                }
                sp.standard_output = inh_out;
                sp.standard_error = inh_err;
                sp.end_with_parent = true;

                std::optional<std::string> prev_sdl;
                host::Result<host::process::Child> spawned(host::Error::other);
                {
                    std::lock_guard lock(mutex);
                    if (preset == "opengl") {
                        prev_sdl = host::process::environment("SDL_RENDER_DRIVER");
                        static_cast<void>(host::process::set_environment("SDL_RENDER_DRIVER", std::string_view("opengl")));
                    }
                    spawned = host::process::spawn(sp);
                    if (preset == "opengl") {
                        static_cast<void>(host::process::set_environment(
                            "SDL_RENDER_DRIVER", prev_sdl ? std::optional<std::string_view>(*prev_sdl) : std::nullopt));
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
