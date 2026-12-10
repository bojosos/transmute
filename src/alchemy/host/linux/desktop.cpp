// Linux host backend, area "desktop": XDG Desktop Entry (.desktop) launchers
// (include/alchemy/host/desktop.hpp).
#include "alchemy/host/desktop.hpp"
#include "alchemy/host/linux/linux.hpp"

#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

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

} // namespace alchemy::host::desktop
