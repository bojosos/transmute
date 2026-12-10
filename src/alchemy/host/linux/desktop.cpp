// Linux host backend, area "desktop": XDG Desktop Entry (.desktop) launchers
// (include/alchemy/host/desktop.hpp).
#include "alchemy/host/desktop.hpp"
#include "alchemy/host/linux/linux.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace alchemy::host::desktop {
namespace {

std::string sanitize_id(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    while (!out.empty() && out.front() == '.') out.erase(out.begin());
    if (out.empty()) out = "app";
    return out;
}

std::string quote_exec_arg(std::string_view arg) {
    std::string out;
    out.push_back('"');
    for (char c : arg) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '%') {
            out += "%%";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

std::string sanitize_value(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '\r' || c == '\n') out.push_back(' ');
        else out.push_back(c);
    }
    return out;
}

Result<std::filesystem::path> desktop_directory() {
    if (const char* override_dir = std::getenv("ALCHEMY_DESKTOP_DIR"); override_dir && *override_dir)
        return std::filesystem::path(override_dir);
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0] == '/')
        return std::filesystem::path(xdg) / "applications";
    if (const char* home = std::getenv("HOME"); home && home[0] == '/')
        return std::filesystem::path(home) / ".local" / "share" / "applications";
    return Error::not_found;
}

} // namespace

Result<std::string> create_shortcut(const Shortcut& shortcut) {
    if (shortcut.executable.empty()) return Error::invalid_argument;
    const auto dir_result = desktop_directory();
    if (!dir_result) return dir_result.error();
    std::error_code ec;
    std::filesystem::create_directories(*dir_result, ec);
    if (ec) return Error::io;

    const std::string stem = "alchemy-" + sanitize_id(shortcut.id.empty() ? shortcut.name : shortcut.id);
    const std::filesystem::path file_path = *dir_result / (stem + ".desktop");

    std::string exec = quote_exec_arg(shortcut.executable);
    for (const auto& arg : shortcut.arguments) {
        exec.push_back(' ');
        exec += quote_exec_arg(arg);
    }

    std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
    if (!out) return Error::io;
    out << "[Desktop Entry]\n"
        << "Type=Application\n"
        << "Version=1.0\n"
        << "Name=" << sanitize_value(shortcut.name.empty() ? shortcut.id : shortcut.name) << '\n'
        << "Exec=" << exec << '\n'
        << "Terminal=false\n"
        << "StartupWMClass=" << sanitize_id(shortcut.id.empty() ? shortcut.name : shortcut.id) << '\n'
        << "Categories=Utility;\n";
    if (!shortcut.icon_path.empty()) out << "Icon=" << sanitize_value(shortcut.icon_path) << '\n';
    if (!shortcut.working_directory.empty()) out << "Path=" << sanitize_value(shortcut.working_directory) << '\n';
    if (!shortcut.comment.empty()) out << "Comment=" << sanitize_value(shortcut.comment) << '\n';
    if (!out) return Error::io;
    return file_path.string();
}

Status remove_shortcut(std::string_view path) {
    if (path.empty()) return {};
    const std::string zpath(path);
    if (::unlink(zpath.c_str()) == 0 || errno == ENOENT) return {};
    return linux_backend::last_error();
}

namespace {

std::optional<std::string> find_on_path(std::string_view name) {
    const char* path_env = std::getenv("PATH");
    if (!path_env || !*path_env) return std::nullopt;
    std::string_view remaining(path_env);
    while (!remaining.empty()) {
        const auto colon = remaining.find(':');
        const auto dir = colon == std::string_view::npos ? remaining : remaining.substr(0, colon);
        if (!dir.empty()) {
            std::string candidate(dir);
            if (candidate.back() != '/') candidate.push_back('/');
            candidate.append(name);
            if (::access(candidate.c_str(), X_OK) == 0) return candidate;
        }
        if (colon == std::string_view::npos) break;
        remaining.remove_prefix(colon + 1);
    }
    return std::nullopt;
}

Result<std::optional<std::string>> run_dialog_helper(const std::string& exe, const std::vector<std::string>& args) {
    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) != 0) return linux_backend::last_error();
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int err = errno;
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return linux_backend::error(err);
    }
    if (pid == 0) {
        ::close(pipefd[0]);
        static_cast<void>(::dup2(pipefd[1], STDOUT_FILENO));
        ::close(pipefd[1]);
        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        argv.push_back(const_cast<char*>(exe.c_str()));
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execv(exe.c_str(), argv.data());
        ::_exit(127);
    }
    ::close(pipefd[1]);
    std::string output;
    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
        if (n > 0) output.append(buf, static_cast<std::size_t>(n));
        else if (n == 0) break;
        else if (errno != EINTR) break;
    }
    ::close(pipefd[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status)) return Error::io;
    const int code = WEXITSTATUS(status);
    if (code == 1) return std::optional<std::string>{std::nullopt}; // cancelled
    if (code != 0) return Error::io;
    while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) output.pop_back();
    if (output.empty()) return std::optional<std::string>{std::nullopt};
    return std::optional<std::string>{std::move(output)};
}

} // namespace

Result<std::optional<std::string>> browse_path(const BrowseRequest& request) {
    if (const char* cloak = std::getenv("ALCHEMY_GUI_CLOAK"); cloak && std::string_view(cloak) == "1") {
        return Error::unsupported;
    }
    const char* display = std::getenv("DISPLAY");
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    if ((!display || !*display) && (!wayland || !*wayland)) return Error::unsupported;

    if (const auto zenity = find_on_path("zenity")) {
        std::vector<std::string> args{"--file-selection"};
        if (request.kind == BrowseKind::folder) args.push_back("--directory");
        if (!request.title.empty()) args.push_back("--title=" + request.title);
        if (!request.initial_directory.empty()) {
            std::string dir = request.initial_directory;
            if (dir.back() != '/') dir.push_back('/');
            args.push_back("--filename=" + dir);
        }
        if (request.kind == BrowseKind::file) {
            for (const auto& f : request.filters) {
                std::string globs = f.pattern;
                for (char& c : globs) if (c == ';') c = ' ';
                args.push_back("--file-filter=" + f.label + " | " + globs);
            }
        }
        return run_dialog_helper(*zenity, args);
    }

    if (const auto kdialog = find_on_path("kdialog")) {
        std::vector<std::string> args;
        if (!request.title.empty()) {
            args.push_back("--title");
            args.push_back(request.title);
        }
        const std::string start_dir = request.initial_directory.empty() ? "." : request.initial_directory;
        if (request.kind == BrowseKind::folder) {
            args.push_back("--getexistingdirectory");
            args.push_back(start_dir);
        } else {
            args.push_back("--getopenfilename");
            args.push_back(start_dir);
            if (!request.filters.empty()) {
                std::string filter;
                for (std::size_t i = 0; i < request.filters.size(); ++i) {
                    if (i) filter.push_back('\n');
                    std::string globs = request.filters[i].pattern;
                    for (char& c : globs) if (c == ';') c = ' ';
                    filter += request.filters[i].label + " (" + globs + ")";
                }
                args.push_back(filter);
            }
        }
        return run_dialog_helper(*kdialog, args);
    }

    return Error::unsupported;
}

} // namespace alchemy::host::desktop
