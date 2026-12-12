#include "alchemy/launcher_script.hpp"
#include "alchemy/bundle.hpp"
#include "alchemy/host/files.hpp"
#include "alchemy/host/sections.hpp"
#include "alchemy/path.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace alchemy {
namespace {

constexpr std::size_t max_launcher_script_bytes = 64 * 1024;

std::string trim(std::string_view sv) {
    std::size_t a = 0, b = sv.size();
    while (a < b && (sv[a] == ' ' || sv[a] == '\t' || sv[a] == '\r' || sv[a] == '\n')) ++a;
    while (b > a && (sv[b - 1] == ' ' || sv[b - 1] == '\t' || sv[b - 1] == '\r' || sv[b - 1] == '\n')) --b;
    return std::string(sv.substr(a, b - a));
}

bool is_posix_shell_shebang(std::string_view first_line) {
    if (!first_line.starts_with("#!")) return false;
    std::string line = trim(first_line.substr(2));
    if (line.empty()) return false;
    std::vector<std::string> parts;
    std::size_t pos = 0;
    while (pos < line.size()) {
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
        const std::size_t start = pos;
        while (pos < line.size() && line[pos] != ' ' && line[pos] != '\t') ++pos;
        if (pos > start) parts.push_back(line.substr(start, pos - start));
    }
    if (parts.empty()) return false;
    auto base = [](std::string_view p) {
        const auto slash = p.find_last_of('/');
        return slash == std::string_view::npos ? p : p.substr(slash + 1);
    };
    std::string_view interp = base(parts[0]);
    if (interp == "env") {
        std::size_t idx = 1;
        while (idx < parts.size() && !parts[idx].empty() && parts[idx][0] == '-') ++idx;
        if (idx >= parts.size()) return false;
        interp = base(parts[idx]);
    }
    return interp == "sh" || interp == "bash" || interp == "zsh" || interp == "dash" || interp == "ash";
}

std::string posix_normalize(std::string_view raw) {
    const bool abs = !raw.empty() && raw[0] == '/';
    std::vector<std::string> comps;
    std::size_t i = 0;
    while (i < raw.size()) {
        while (i < raw.size() && raw[i] == '/') ++i;
        const std::size_t start = i;
        while (i < raw.size() && raw[i] != '/') ++i;
        if (i == start) break;
        const auto seg = raw.substr(start, i - start);
        if (seg == ".") continue;
        if (seg == "..") {
            if (!comps.empty() && comps.back() != "..") comps.pop_back();
            else if (!abs) comps.emplace_back("..");
            continue;
        }
        comps.emplace_back(seg);
    }
    std::string out = abs ? "/" : "";
    for (std::size_t k = 0; k < comps.size(); ++k) {
        if (k) out.push_back('/');
        out += comps[k];
    }
    if (out.empty()) out = abs ? "/" : ".";
    return out;
}

std::string posix_dirname(std::string_view raw) {
    std::string s(raw);
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    const auto slash = s.find_last_of('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    if (slash > 0 && s[slash - 1] == '/') {
        const auto prev = s.find_last_not_of('/', slash);
        return prev == std::string::npos ? "/" : s.substr(0, prev + 1);
    }
    return s.substr(0, slash);
}

std::string posix_basename(std::string_view raw) {
    std::string s(raw);
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    if (s == "/") return "/";
    const auto slash = s.find_last_of('/');
    return slash == std::string::npos ? s : s.substr(slash + 1);
}

bool is_var_start(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool is_var_char(char c) { return is_var_start(c) || (c >= '0' && c <= '9'); }

struct EvalState {
    std::map<std::string, std::string> vars;
    std::map<std::string, std::string> exported;
    std::vector<std::string> positional;
    std::string cwd;

    std::string lookup(const std::string& name) const {
        if (const auto it = vars.find(name); it != vars.end()) return it->second;
        return {};
    }

    std::string eval_command_sub(std::string_view cmd);
    std::string expand_string(std::string_view text, bool in_double_quotes);
    std::vector<std::string> split_words(std::string_view line, bool* spliced_at_out = nullptr);
};

// Unescape sed pattern/replacement escapes like \/ -> /
std::string unescape_sed(std::string_view s, char delim) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size() && (s[i + 1] == delim || s[i + 1] == '\\')) {
            out.push_back(s[++i]);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string apply_sed_expr(std::string input, std::string_view expr) {
    if (expr.size() < 4 || expr[0] != 's') return input;
    const char delim = expr[1];
    std::size_t i = 2;
    auto read_part = [&]() -> std::optional<std::string> {
        const std::size_t start = i;
        while (i < expr.size()) {
            if (expr[i] == '\\' && i + 1 < expr.size()) { i += 2; continue; }
            if (expr[i] == delim) {
                std::string part = unescape_sed(expr.substr(start, i - start), delim);
                ++i;
                return part;
            }
            ++i;
        }
        return std::nullopt;
    };
    const auto pat = read_part();
    const auto rep = read_part();
    if (!pat || !rep || pat->empty()) return input;
    const std::string_view flags = expr.substr(i);
    const bool global = flags.find('g') != std::string_view::npos;
    // Handle optional leading ^ and trailing $ anchors cleanly.
    std::string needle = *pat;
    bool anchor_start = false, anchor_end = false;
    if (!needle.empty() && needle.front() == '^') { anchor_start = true; needle.erase(needle.begin()); }
    if (!needle.empty() && needle.back() == '$') { anchor_end = true; needle.pop_back(); }
    if (anchor_start && anchor_end) return input == needle ? *rep : input;
    if (anchor_start) return input.starts_with(needle) ? (*rep + input.substr(needle.size())) : input;
    if (anchor_end) {
        return input.ends_with(needle) ? (input.substr(0, input.size() - needle.size()) + *rep) : input;
    }
    std::size_t pos = 0;
    while ((pos = input.find(needle, pos)) != std::string::npos) {
        input.replace(pos, needle.size(), *rep);
        pos += rep->size();
        if (!global) break;
    }
    return input;
}

std::string EvalState::eval_command_sub(std::string_view cmd) {
    const std::string cleaned = trim(cmd);
    if (cleaned.empty()) return {};

    // Support simple pipelines: `echo ... | sed -e 's/...'`
    {
        int quote = 0, depth = 0;
        std::size_t pipe_pos = std::string::npos;
        for (std::size_t i = 0; i < cleaned.size(); ++i) {
            const char c = cleaned[i];
            if (c == '\\' && quote != '\'' && i + 1 < cleaned.size()) { ++i; continue; }
            if (quote == 0 && (c == '\'' || c == '"')) { quote = c; continue; }
            if (quote == c) { quote = 0; continue; }
            if (quote != '\'') {
                if (c == '$' && i + 1 < cleaned.size() && cleaned[i + 1] == '(') { ++depth; ++i; continue; }
                if (c == ')' && depth > 0) { --depth; continue; }
            }
            if (quote == 0 && depth == 0 && c == '|' && (i + 1 >= cleaned.size() || cleaned[i + 1] != '|')) {
                pipe_pos = i;
                break;
            }
        }
        if (pipe_pos != std::string::npos) {
            std::string acc = eval_command_sub(cleaned.substr(0, pipe_pos));
            const auto rhs = split_words(cleaned.substr(pipe_pos + 1));
            if (!rhs.empty() && rhs[0] == "sed") {
                for (std::size_t k = 1; k < rhs.size(); ++k) {
                    if (rhs[k] == "-e" && k + 1 < rhs.size()) { acc = apply_sed_expr(std::move(acc), rhs[++k]); }
                    else if (!rhs[k].empty() && rhs[k][0] != '-') { acc = apply_sed_expr(std::move(acc), rhs[k]); }
                }
            }
            return acc;
        }
    }

    // Support `cd <dir> && pwd` (ubiquitous macOS wrapper idiom).
    {
        int quote = 0, depth = 0;
        std::size_t and_pos = std::string::npos;
        for (std::size_t i = 0; i + 1 < cleaned.size(); ++i) {
            const char c = cleaned[i];
            if (c == '\\' && quote != '\'' && i + 1 < cleaned.size()) { ++i; continue; }
            if (quote == 0 && (c == '\'' || c == '"')) { quote = c; continue; }
            if (quote == c) { quote = 0; continue; }
            if (quote != '\'') {
                if (c == '$' && cleaned[i + 1] == '(') { ++depth; ++i; continue; }
                if (c == ')' && depth > 0) { --depth; continue; }
            }
            if (quote == 0 && depth == 0 && c == '&' && cleaned[i + 1] == '&') {
                and_pos = i;
                break;
            }
        }
        if (and_pos != std::string::npos) {
            EvalState sub = *this;
            const auto lhs = sub.split_words(cleaned.substr(0, and_pos));
            if (lhs.size() >= 2 && lhs[0] == "cd") {
                std::size_t arg = 1;
                if (lhs[arg] == "--" && arg + 1 < lhs.size()) ++arg;
                const std::string& target = lhs[arg];
                sub.cwd = target.starts_with('/') ? posix_normalize(target) : posix_normalize(sub.cwd + "/" + target);
            }
            return sub.eval_command_sub(cleaned.substr(and_pos + 2));
        }
    }

    const auto words = split_words(cleaned);
    if (words.empty()) return {};
    if (words[0] == "pwd") return cwd;
    if (words[0] == "dirname" && words.size() >= 2) return posix_dirname(words.back());
    if (words[0] == "basename" && words.size() >= 2) {
        std::string b = posix_basename(words[1]);
        if (words.size() >= 3 && b.ends_with(words[2]) && b.size() > words[2].size())
            b.resize(b.size() - words[2].size());
        return b;
    }
    if (words[0] == "echo" || words[0] == "printf") {
        std::size_t start = 1;
        if (words[0] == "echo" && start < words.size() && words[start] == "-n") ++start;
        if (words[0] == "printf" && start < words.size() && words[start] == "%s") ++start;
        std::string out;
        for (std::size_t k = start; k < words.size(); ++k) {
            if (k > start) out.push_back(' ');
            out += words[k];
        }
        return out;
    }
    if (words[0] == "readlink" && words.size() >= 2) {
        const std::string& arg = words.back();
        return arg.starts_with('/') ? posix_normalize(arg) : posix_normalize(cwd + "/" + arg);
    }
    return {};
}

std::string EvalState::expand_string(std::string_view text, bool in_double_quotes) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\\' && i + 1 < text.size()) {
            const char next = text[i + 1];
            if (!in_double_quotes || next == '"' || next == '\\' || next == '$' || next == '`') {
                out.push_back(next);
                ++i;
                continue;
            }
        }
        if (c == '`') {
            std::size_t end = i + 1;
            while (end < text.size() && text[end] != '`') {
                if (text[end] == '\\' && end + 1 < text.size()) ++end;
                ++end;
            }
            if (end < text.size()) {
                out += eval_command_sub(text.substr(i + 1, end - (i + 1)));
                i = end;
                continue;
            }
        }
        if (c == '$' && i + 1 < text.size()) {
            const char next = text[i + 1];
            if (next == '(') {
                int depth = 1;
                int q = 0;
                std::size_t end = i + 2;
                while (end < text.size() && depth > 0) {
                    const char ch = text[end];
                    if (ch == '\\' && q != '\'' && end + 1 < text.size()) { end += 2; continue; }
                    if (q == 0 && (ch == '\'' || ch == '"')) { q = ch; ++end; continue; }
                    if (q == ch) { q = 0; ++end; continue; }
                    if (q == 0) {
                        if (ch == '(') ++depth;
                        else if (ch == ')') --depth;
                    }
                    ++end;
                }
                if (depth == 0) {
                    out += eval_command_sub(text.substr(i + 2, (end - 1) - (i + 2)));
                    i = end - 1;
                    continue;
                }
            } else if (next == '{') {
                const std::size_t close = text.find('}', i + 2);
                if (close != std::string_view::npos) {
                    const auto inner = text.substr(i + 2, close - (i + 2));
                    std::size_t nend = 0;
                    while (nend < inner.size() && (is_var_char(inner[nend]) || (nend == 0 && inner[nend] >= '0' && inner[nend] <= '9')))
                        ++nend;
                    const std::string name(inner.substr(0, nend));
                    const std::string_view op = inner.substr(nend);
                    std::string val = lookup(name);
                    if (op.starts_with(":-") && val.empty()) val = expand_string(op.substr(2), in_double_quotes);
                    else if (op.starts_with("-") && !vars.contains(name)) val = expand_string(op.substr(1), in_double_quotes);
                    else if (op.starts_with("%")) {
                        const std::string suffix = expand_string(op.starts_with("%%") ? op.substr(2) : op.substr(1), false);
                        if (!suffix.empty() && val.ends_with(suffix)) val.resize(val.size() - suffix.size());
                    } else if (op.starts_with("#")) {
                        const std::string prefix = expand_string(op.starts_with("##") ? op.substr(2) : op.substr(1), false);
                        if (!prefix.empty() && val.starts_with(prefix)) val.erase(0, prefix.size());
                    }
                    out += val;
                    i = close;
                    continue;
                }
            } else if (next >= '0' && next <= '9') {
                out += lookup(std::string(1, next));
                ++i;
                continue;
            } else if (is_var_start(next)) {
                std::size_t end = i + 2;
                while (end < text.size() && is_var_char(text[end])) ++end;
                out += lookup(std::string(text.substr(i + 1, end - (i + 1))));
                i = end - 1;
                continue;
            }
        }
        out.push_back(c);
    }
    return out;
}

std::vector<std::string> EvalState::split_words(std::string_view line, bool* spliced_at_out) {
    std::vector<std::string> words;
    std::size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) ++i;
        if (i >= line.size() || line[i] == '#') break;
        std::string current;
        bool has_word = false;
        bool is_at = false;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r') {
            const char c = line[i];
            if (c == '\'') {
                has_word = true;
                ++i;
                const std::size_t start = i;
                while (i < line.size() && line[i] != '\'') ++i;
                current.append(line.substr(start, i - start));
                if (i < line.size()) ++i;
            } else if (c == '"') {
                has_word = true;
                ++i;
                const std::size_t start = i;
                int sub_depth = 0;
                while (i < line.size()) {
                    if (line[i] == '\\' && i + 1 < line.size()) { i += 2; continue; }
                    if (line[i] == '$' && i + 1 < line.size() && line[i + 1] == '(') { ++sub_depth; i += 2; continue; }
                    if (line[i] == ')' && sub_depth > 0) { --sub_depth; ++i; continue; }
                    if (line[i] == '"' && sub_depth == 0) break;
                    ++i;
                }
                const auto inner = line.substr(start, i - start);
                if (i < line.size()) ++i;
                if ((inner == "$@" || inner == "${@}" || inner == "$*") && current.empty()) {
                    is_at = true;
                } else {
                    current += expand_string(inner, true);
                }
            } else {
                has_word = true;
                const std::size_t start = i;
                int sub_depth = 0;
                while (i < line.size()) {
                    if (line[i] == '\\' && i + 1 < line.size()) { i += 2; continue; }
                    if (line[i] == '$' && i + 1 < line.size() && line[i + 1] == '(') { ++sub_depth; i += 2; continue; }
                    if (line[i] == ')' && sub_depth > 0) { --sub_depth; ++i; continue; }
                    if (sub_depth == 0 && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\'' || line[i] == '"'))
                        break;
                    ++i;
                }
                const auto raw = line.substr(start, i - start);
                if ((raw == "$@" || raw == "${@}" || raw == "$*") && current.empty()) {
                    is_at = true;
                } else {
                    current += expand_string(raw, false);
                }
            }
        }
        if (is_at) {
            if (spliced_at_out) *spliced_at_out = true;
            for (const auto& arg : positional) words.push_back(arg);
        } else if (has_word) {
            words.push_back(std::move(current));
        }
    }
    return words;
}

bool is_assignment_word(std::string_view w, std::string& name, std::string& val) {
    const auto eq = w.find('=');
    if (eq == std::string_view::npos || eq == 0 || !is_var_start(w[0])) return false;
    for (std::size_t i = 1; i < eq; ++i) if (!is_var_char(w[i])) return false;
    name = std::string(w.substr(0, eq));
    val = std::string(w.substr(eq + 1));
    return true;
}

std::filesystem::path resolve_guest_to_host(std::string_view guest) {
    if (const auto mapped = guest_root_host_path(guest)) return *mapped;
    if (guest.size() >= 11 && guest.starts_with("/Volumes/") && guest[10] == '/' &&
        ((guest[9] >= 'A' && guest[9] <= 'Z') || (guest[9] >= 'a' && guest[9] <= 'z'))) {
        const auto drive_path = utf8_path(std::string(1, guest[9]) + ":" + std::string(guest.substr(10)));
        std::error_code ec;
        if (std::filesystem::exists(drive_path, ec)) return drive_path;
    }
    return utf8_path(guest);
}

void set_env_entry(std::vector<std::string>& env, const std::string& key, const std::string& val) {
    const std::string prefix = key + "=";
    for (auto& entry : env) {
        if (entry.starts_with(prefix)) {
            entry = prefix + val;
            return;
        }
    }
    env.push_back(prefix + val);
}

} // namespace

std::optional<ResolvedLauncherScript> resolve_shebang_launcher(
    const std::filesystem::path& input_path,
    const std::vector<std::string>& guest_arguments,
    const std::vector<std::string>& environment) {
    std::error_code ec;
    std::filesystem::path path = input_path;
    if (std::filesystem::is_directory(path, ec)) {
        try {
            path = discover_program(path);
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    if (!std::filesystem::is_regular_file(path, ec)) return std::nullopt;
    const auto fsize = std::filesystem::file_size(path, ec);
    if (ec || fsize < 4 || fsize > max_launcher_script_bytes) return std::nullopt;

    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    char sig[2]{};
    in.read(sig, 2);
    if (in.gcount() != 2 || sig[0] != '#' || sig[1] != '!') return std::nullopt;

    std::string content(static_cast<std::size_t>(fsize), '\0');
    in.seekg(0);
    in.read(content.data(), static_cast<std::streamsize>(content.size()));
    const auto nl = content.find('\n');
    const std::string_view first_line(content.data(), nl == std::string::npos ? content.size() : nl);
    if (!is_posix_shell_shebang(first_line)) return std::nullopt;

    EvalState state;
    for (const auto& entry : environment) {
        const auto eq = entry.find('=');
        if (eq != std::string::npos && eq > 0) state.vars[entry.substr(0, eq)] = entry.substr(eq + 1);
    }
    const std::string script_guest = guest_path_string(std::filesystem::absolute(path, ec));
    state.vars["0"] = script_guest;
    state.cwd = posix_dirname(script_guest);
    state.positional = guest_arguments;
    for (std::size_t i = 0; i < guest_arguments.size() && i < 9; ++i)
        state.vars[std::to_string(i + 1)] = guest_arguments[i];

    std::optional<std::vector<std::string>> exec_cmd;
    bool exec_spliced_at = false;
    bool changed_dir = false;

    std::size_t line_start = (nl == std::string::npos) ? content.size() : nl + 1;
    while (line_start < content.size()) {
        const auto next_nl = content.find('\n', line_start);
        const std::size_t line_end = (next_nl == std::string::npos) ? content.size() : next_nl;
        std::string line = trim(std::string_view(content).substr(line_start, line_end - line_start));
        line_start = (next_nl == std::string::npos) ? content.size() : next_nl + 1;
        if (line.empty() || line[0] == '#') continue;

        bool spliced = false;
        auto words = state.split_words(line, &spliced);
        if (words.empty()) continue;

        if (words[0] == "export") {
            for (std::size_t k = 1; k < words.size(); ++k) {
                std::string name, val;
                if (is_assignment_word(words[k], name, val)) {
                    state.vars[name] = val;
                    state.exported[name] = val;
                } else if (!words[k].empty() && is_var_start(words[k][0])) {
                    state.exported[words[k]] = state.lookup(words[k]);
                }
            }
            continue;
        }
        if (words[0] == "unset") {
            for (std::size_t k = 1; k < words.size(); ++k) {
                state.vars.erase(words[k]);
                state.exported.erase(words[k]);
            }
            continue;
        }
        if (words[0] == "cd" && words.size() >= 2) {
            std::size_t arg = 1;
            if (words[arg] == "--" && arg + 1 < words.size()) ++arg;
            const std::string& target = words[arg];
            state.cwd = target.starts_with('/') ? posix_normalize(target) : posix_normalize(state.cwd + "/" + target);
            changed_dir = true;
            continue;
        }
        if (words[0] == "exec") {
            std::size_t idx = 1;
            while (idx < words.size() && words[idx] == "-a" && idx + 1 < words.size()) idx += 2;
            if (idx < words.size() && words[idx] == "--") ++idx;
            if (idx < words.size()) {
                exec_cmd = std::vector<std::string>(words.begin() + static_cast<std::ptrdiff_t>(idx), words.end());
                exec_spliced_at = spliced;
                break;
            }
            continue;
        }
        // Leading VAR=VAL assignments on the line.
        std::size_t k = 0;
        std::vector<std::pair<std::string, std::string>> temp_assigns;
        while (k < words.size()) {
            std::string name, val;
            if (!is_assignment_word(words[k], name, val)) break;
            temp_assigns.emplace_back(std::move(name), std::move(val));
            ++k;
        }
        if (k == words.size()) {
            for (const auto& [name, val] : temp_assigns) {
                state.vars[name] = val;
                if (state.exported.contains(name)) state.exported[name] = val;
            }
            continue;
        }
        // A bare command line launching a path (e.g. `"$DIR/real_app" "$@"` without `exec`).
        if (words[k].find('/') != std::string::npos) {
            for (const auto& [name, val] : temp_assigns) state.exported[name] = val;
            exec_cmd = std::vector<std::string>(words.begin() + static_cast<std::ptrdiff_t>(k), words.end());
            exec_spliced_at = spliced;
        }
    }

    if (!exec_cmd || exec_cmd->empty()) {
        throw std::runtime_error("shell launcher script '" + path_utf8(path) +
                                 "' did not resolve to an executable target");
    }

    const std::string& raw_target = (*exec_cmd)[0];
    const std::string norm_target = raw_target.starts_with('/')
        ? posix_normalize(raw_target)
        : posix_normalize(state.cwd + "/" + raw_target);
    const std::filesystem::path target_host = resolve_guest_to_host(norm_target);
    if (!std::filesystem::is_regular_file(target_host, ec)) {
        throw std::runtime_error("shell launcher script '" + path_utf8(path) +
                                 "' resolved to missing target '" + norm_target + "' (" + path_utf8(target_host) + ")");
    }

    ResolvedLauncherScript resolved;
    resolved.host_path = target_host;
    resolved.arguments.assign(exec_cmd->begin() + 1, exec_cmd->end());
    if (!exec_spliced_at && !guest_arguments.empty()) {
        // Wrapper scripts like SuperTux's `exec "$SUPERTUX_RESOURCES/bin/supertux2"` omit `"$@"`
        // so forward any CLI arguments passed by the user cleanly.
        resolved.arguments.insert(resolved.arguments.end(), guest_arguments.begin(), guest_arguments.end());
    }
    resolved.environment = environment;
    for (const auto& [k, v] : state.exported) {
        set_env_entry(resolved.environment, k, v);
        if (k == "DYLD_LIBRARY_PATH" || k == "DYLD_FALLBACK_LIBRARY_PATH") {
            std::size_t pos = 0;
            while (pos < v.size()) {
                const auto colon = v.find(':', pos);
                const auto seg = std::string_view(v).substr(pos, colon == std::string::npos ? std::string::npos : colon - pos);
                if (!seg.empty()) {
                    const auto norm = seg.starts_with('/') ? posix_normalize(seg) : posix_normalize(state.cwd + "/" + std::string(seg));
                    const auto host_dir = resolve_guest_to_host(norm);
                    if (std::filesystem::is_directory(host_dir, ec)) resolved.dylib_directories.push_back(host_dir);
                }
                if (colon == std::string::npos) break;
                pos = colon + 1;
            }
        }
    }
    if (changed_dir) resolved.working_directory = resolve_guest_to_host(state.cwd);
    return resolved;
}

namespace {

std::uint16_t read_u16_le(const unsigned char* p) noexcept {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}
std::uint32_t read_u32_le(const unsigned char* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
std::uint64_t read_u64_le(const unsigned char* p) noexcept {
    return static_cast<std::uint64_t>(read_u32_le(p)) | (static_cast<std::uint64_t>(read_u32_le(p + 4)) << 32);
}

bool embeds_sdl2_air1_metallib(std::span<const unsigned char> buf) noexcept {
    const std::string_view bytes(reinterpret_cast<const char*>(buf.data()), buf.size());
    std::size_t cursor = 0;
    for (;;) {
        const auto sdl_off = bytes.find("SDL_Solid_vertex", cursor);
        if (sdl_off == std::string_view::npos) break;
        cursor = sdl_off + 1;
        // SDL2's embedded metallib starts right before "SDL_Solid_vertex" (typically ~100 bytes earlier).
        const std::size_t search_begin = sdl_off > 4096 ? sdl_off - 4096 : 0;
        for (std::size_t off = search_begin; off + 96 <= sdl_off; ++off) {
            if (buf[off] != 'M' || buf[off + 1] != 'T' || buf[off + 2] != 'L' || buf[off + 3] != 'B') continue;
            const auto fl_off = read_u64_le(buf.data() + off + 24);
            if (fl_off < 88 || fl_off > buf.size() - off - 16) continue;
            const auto entry_sz = read_u32_le(buf.data() + off + static_cast<std::size_t>(fl_off) + 4);
            if (entry_sz < 16 || off + fl_off + 4 + entry_sz > buf.size()) continue;
            const std::size_t tags_off = off + static_cast<std::size_t>(fl_off) + 8;
            const std::size_t tags_len = entry_sz - 4;
            std::size_t p = 0;
            while (p + 6 <= tags_len) {
                const auto* tag = buf.data() + tags_off + p;
                if (tag[0] == 'E' && tag[1] == 'N' && tag[2] == 'D' && tag[3] == 'T') break;
                const auto tlen = read_u16_le(tag + 4);
                if (p + 6 + tlen > tags_len) break;
                if (tag[0] == 'V' && tag[1] == 'E' && tag[2] == 'R' && tag[3] == 'S' && tlen >= 8) {
                    const auto air_major = read_u16_le(tag + 6);
                    if (air_major < 2) return true;
                }
                p += 6 + tlen;
            }
        }
    }
    return false;
}

bool file_embeds_sdl2_air1_metallib(const std::filesystem::path& file) {
    // This probe precedes every top-level launch. Scan the shared file
    // pages directly instead of copying even large, non-SDL executables.
    const auto opened = host::files::open(path_utf8(file), host::files::Access::read,
                                          host::files::Create::open_existing, host::files::open_sequential);
    if (!opened) return false;
    const host::OwnedHandle handle(*opened);
    const auto size = host::files::size(handle.get());
    if (!size || *size < 128 || *size > 256ULL * 1024 * 1024) return false;
    const auto length = static_cast<std::size_t>(*size);
    if (const auto created = host::sections::create_file_section(handle.get(), false)) {
        const host::OwnedHandle section(*created);
        if (const auto view = host::sections::map(section.get(), 0, length, false)) {
            const auto found = embeds_sdl2_air1_metallib({reinterpret_cast<const unsigned char*>(*view), length});
            static_cast<void>(host::sections::unmap(*view));
            return found;
        }
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    std::vector<unsigned char> buf(length);
    return in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(length)) &&
           embeds_sdl2_air1_metallib(buf);
}

} // namespace

bool uses_legacy_sdl2_air1_metallib(const std::filesystem::path& input_path) {
    std::error_code ec;
    std::filesystem::path exe = input_path;
    if (std::filesystem::is_directory(exe, ec)) {
        try { exe = discover_program(exe); } catch (const std::exception&) { return false; }
    }
    if (!std::filesystem::is_regular_file(exe, ec)) return false;
    if (file_embeds_sdl2_air1_metallib(exe)) return true;

    // Also inspect sibling bundled libSDL2*.dylib or SDL2.framework under Contents/Frameworks or Contents/MacOS.
    const auto parent = exe.parent_path();
    const auto grand = parent.parent_path();
    for (const auto& dir : {parent, grand / "Frameworks", grand / "MacOS", grand.parent_path() / "Frameworks"}) {
        if (!std::filesystem::is_directory(dir, ec)) continue;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            const auto name = path_utf8(entry.path().filename());
            if (entry.is_regular_file(ec) &&
                (name.starts_with("libSDL2") || name.starts_with("SDL2")) &&
                (name.ends_with(".dylib") || name == "SDL2")) {
                if (file_embeds_sdl2_air1_metallib(entry.path())) return true;
            } else if (entry.is_directory(ec) && name == "SDL2.framework") {
                for (const auto& sub : {entry.path() / "Versions" / "A" / "SDL2", entry.path() / "SDL2"}) {
                    if (std::filesystem::is_regular_file(sub, ec) && file_embeds_sdl2_air1_metallib(sub)) return true;
                }
            }
        }
    }
    return false;
}

} // namespace alchemy
