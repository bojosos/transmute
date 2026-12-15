// The built-in POSIX shell subset of Alchemy children (/bin/sh, system(),
// popen()) and the env tool. Project-authored; it never runs a host shell.
// Unsupported syntax fails explicitly with status 2 (docs/ALCHEMY_PROCESS.md).
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "alchemy/darwin_process.hpp"
#include "alchemy/darwin_version.hpp"
#include "alchemy/alchemy_root.hpp"
#include "alchemy/darwin/libsystem/errno.hpp"
#include "alchemy/darwin/libsystem/fs/guest_metadata.hpp"
#include "alchemy/darwin/libsystem/fs/shell_terminal.hpp"
#include "alchemy/darwin/libsystem/fs/symlink_records.hpp"
#include "alchemy/darwin/libsystem/mach/host_vm.hpp"
#include "alchemy/darwin/libsystem/misc/catalog.hpp"
#include "alchemy/darwin/libsystem/system_directories.hpp"
#include "open_file_status.hpp"
#include "alchemy/darwin/launchd/launchctl.hpp"
#include "alchemy/host/files.hpp"
#include "alchemy/host/net.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/sync.hpp"
#include "alchemy/path.hpp"
#include "alchemy/process_tree.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <thread>

namespace alchemy {
namespace {

struct SyntaxError { std::string message; };

// ---- syntax -----------------------------------------------------------------------------------
struct Part {
    enum class Kind { literal, parameter } kind{Kind::literal};
    std::string text;         // literal text or parameter name
    std::string fallback;     // ${NAME:-word} / ${NAME-word}
    bool quoted{};            // inside quotes: no field splitting
    bool has_fallback{}, fallback_if_empty{};
};
struct Word {
    std::vector<Part> parts;
    bool any_quoted{};
    [[nodiscard]] bool plain(std::string_view value) const {
        return parts.size() == 1 && parts[0].kind == Part::Kind::literal && !parts[0].quoted && parts[0].text == value;
    }
    [[nodiscard]] std::optional<std::string> literal() const {
        std::string result;
        for (const auto& part : parts) { if (part.kind != Part::Kind::literal) return std::nullopt; result += part.text; }
        return result;
    }
};
struct Redirect { int fd{}; std::string op; Word target; };
struct AndOr;
using Script = std::vector<AndOr>;
struct Command {
    std::vector<std::pair<std::string, Word>> assignments;
    std::vector<Word> words;
    std::vector<Redirect> redirects;
    std::shared_ptr<const Script> group;
};
struct Pipeline { std::vector<Command> commands; bool negate{}; };
struct AndOr { std::vector<Pipeline> pipelines; std::vector<std::string> operators; };

struct Token {
    enum class Kind { word, op, io_number, end } kind{Kind::end};
    std::string op;
    Word word;
    int number{};
};

bool name_start(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool name_char(char c) { return name_start(c) || (c >= '0' && c <= '9'); }

class Lexer {
public:
    explicit Lexer(std::string_view value) : input(value) {}
    std::vector<Token> tokens() {
        std::vector<Token> result;
        for (;;) {
            while (at < input.size() && (input[at] == ' ' || input[at] == '\t' || (input[at] == '\\' && at + 1 < input.size() && input[at + 1] == '\n'))) at += input[at] == '\\' ? 2 : 1;
            if (at >= input.size()) break;
            const char c = input[at];
            if (c == '#') { while (at < input.size() && input[at] != '\n') ++at; continue; }
            if (c == '\n' || c == ';') {
                if (c == ';' && at + 1 < input.size() && input[at + 1] == ';') throw SyntaxError{"case clauses (;;) are not supported"};
                ++at; result.push_back(op(";")); continue;
            }
            if (c == '&') {
                if (at + 1 < input.size() && input[at + 1] == '&') { at += 2; result.push_back(op("&&")); continue; }
                throw SyntaxError{"background jobs (&) are not supported"};
            }
            if (c == '|') {
                if (at + 1 < input.size() && input[at + 1] == '|') { at += 2; result.push_back(op("||")); continue; }
                ++at; result.push_back(op("|")); continue;
            }
            if (c == '(' || c == ')') throw SyntaxError{"subshells and functions are not supported"};
            if (c == '<' || c == '>') { result.push_back(redirection(-1)); continue; }
            // An all-digit word directly followed by a redirection is its descriptor.
            if (c >= '0' && c <= '9') {
                auto end = at;
                while (end < input.size() && input[end] >= '0' && input[end] <= '9') ++end;
                if (end < input.size() && (input[end] == '<' || input[end] == '>') && end - at < 4) {
                    const int fd = std::stoi(std::string(input.substr(at, end - at)));
                    at = end;
                    result.push_back(redirection(fd));
                    continue;
                }
            }
            Token token; token.kind = Token::Kind::word; token.word = word();
            result.push_back(std::move(token));
        }
        Token end; end.kind = Token::Kind::end;
        result.push_back(end);
        return result;
    }

private:
    static Token op(std::string value) { Token token; token.kind = Token::Kind::op; token.op = std::move(value); return token; }
    Token redirection(int fd) {
        std::string value(1, input[at++]);
        if (at < input.size()) {
            const char next = input[at];
            if (value == "<" && next == '<') throw SyntaxError{"here-documents are not supported"};
            if ((value == ">" && (next == '>' || next == '&' || next == '|')) || (value == "<" && (next == '&' || next == '>'))) { value += next; ++at; }
        }
        Token token; token.kind = Token::Kind::io_number; token.op = value;
        token.number = fd >= 0 ? fd : (value[0] == '<' ? 0 : 1);
        return token;
    }
    void literal(Word& result, std::string value, bool quoted) {
        if (!result.parts.empty() && result.parts.back().kind == Part::Kind::literal && result.parts.back().quoted == quoted)
            result.parts.back().text += value;
        else { Part part; part.text = std::move(value); part.quoted = quoted; result.parts.push_back(std::move(part)); }
    }
    void parameter(Word& result, bool quoted) {
        ++at;   // '$'
        if (at >= input.size()) { literal(result, "$", quoted); return; }
        Part part; part.kind = Part::Kind::parameter; part.quoted = quoted;
        const char c = input[at];
        if (c == '(') throw SyntaxError{"command substitution and arithmetic $(...) are not supported"};
        if (c == '{') {
            const auto end = input.find('}', at);
            if (end == std::string_view::npos) throw SyntaxError{"unterminated ${"};
            const auto body = std::string(input.substr(at + 1, end - at - 1));
            at = end + 1;
            std::size_t n = 0;
            if (!body.empty() && (body[0] == '?' || body[0] == '#' || body[0] == '@' || body[0] == '*' || body[0] == '$' || (body[0] >= '0' && body[0] <= '9'))) n = 1;
            else while (n < body.size() && name_char(body[n])) ++n;
            if (n == 0) throw SyntaxError{"unsupported parameter expansion ${" + body + "}"};
            part.text = body.substr(0, n);
            if (n < body.size()) {
                const auto rest = body.substr(n);
                if (rest.starts_with(":-")) { part.has_fallback = true; part.fallback_if_empty = true; part.fallback = rest.substr(2); }
                else if (rest.starts_with("-")) { part.has_fallback = true; part.fallback = rest.substr(1); }
                else throw SyntaxError{"unsupported parameter expansion ${" + body + "}"};
                if (part.fallback.find_first_of("$`\"'\\") != std::string::npos) throw SyntaxError{"unsupported parameter expansion ${" + body + "}"};
            }
        } else if (c == '?' || c == '#' || c == '@' || c == '*' || c == '$' || (c >= '0' && c <= '9')) {
            part.text = std::string(1, c); ++at;
        } else if (c == '!' || c == '-') {
            throw SyntaxError{std::string("unsupported special parameter $") + c};
        } else if (name_start(c)) {
            const auto begin = at;
            while (at < input.size() && name_char(input[at])) ++at;
            part.text = std::string(input.substr(begin, at - begin));
        } else { literal(result, "$", quoted); return; }
        result.parts.push_back(std::move(part));
    }
    Word word() {
        Word result;
        bool first = true;
        while (at < input.size()) {
            const char c = input[at];
            if (c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '&' || c == '|' || c == '<' || c == '>' || c == '(' || c == ')') break;
            if (c == '\'') {
                const auto end = input.find('\'', at + 1);
                if (end == std::string_view::npos) throw SyntaxError{"unterminated single quote"};
                literal(result, std::string(input.substr(at + 1, end - at - 1)), true);
                result.any_quoted = true;
                at = end + 1;
            } else if (c == '"') {
                ++at; result.any_quoted = true;
                literal(result, "", true);
                for (;;) {
                    if (at >= input.size()) throw SyntaxError{"unterminated double quote"};
                    const char d = input[at];
                    if (d == '"') { ++at; break; }
                    if (d == '`') throw SyntaxError{"command substitution (backquotes) is not supported"};
                    if (d == '\\' && at + 1 < input.size() && std::string_view("$`\"\\\n").find(input[at + 1]) != std::string_view::npos) {
                        if (input[at + 1] != '\n') literal(result, std::string(1, input[at + 1]), true);
                        at += 2; continue;
                    }
                    if (d == '$') { parameter(result, true); continue; }
                    literal(result, std::string(1, d), true); ++at;
                }
            } else if (c == '\\') {
                if (at + 1 < input.size()) { if (input[at + 1] != '\n') literal(result, std::string(1, input[at + 1]), true); at += 2; }
                else { literal(result, "\\", false); ++at; }
            } else if (c == '$') {
                parameter(result, false);
            } else if (c == '`') {
                throw SyntaxError{"command substitution (backquotes) is not supported"};
            } else if (c == '*' || c == '?') {
                throw SyntaxError{std::string("pathname expansion (") + c + ") is not supported; quote the character"};
            } else if (c == '~' && first && (at + 1 >= input.size() || input[at + 1] == '/' || input[at + 1] == ' ' || input[at + 1] == '\t' || input[at + 1] == '\n' || input[at + 1] == ';')) {
                Part part; part.kind = Part::Kind::parameter; part.text = "HOME"; part.quoted = true;
                result.parts.push_back(std::move(part)); ++at;
            } else {
                literal(result, std::string(1, c), false); ++at;
            }
            first = false;
        }
        return result;
    }
    std::string_view input;
    std::size_t at{};
};

class Parser {
public:
    explicit Parser(std::vector<Token> value) : tokens(std::move(value)) {}
    Script script() {
        Script result;
        for (;;) {
            while (is_op(";")) ++at;
            if (depth && peek().kind == Token::Kind::word && peek().word.plain("}")) {
                if (result.empty()) throw SyntaxError{"empty command group"};
                ++at;
                break;
            }
            if (peek().kind == Token::Kind::end) {
                if (depth) throw SyntaxError{"unterminated command group"};
                break;
            }
            result.push_back(and_or());
            if (peek().kind == Token::Kind::end && !depth) break;
            if (!is_op(";")) throw SyntaxError{"unexpected " + describe(peek())};
        }
        return result;
    }

private:
    const Token& peek() const { return tokens[at]; }
    bool is_op(std::string_view value) const { return peek().kind == Token::Kind::op && peek().op == value; }
    static std::string describe(const Token& token) {
        if (token.kind == Token::Kind::op || token.kind == Token::Kind::io_number) return "'" + token.op + "'";
        if (token.kind == Token::Kind::end) return "end of input";
        return "word";
    }
    AndOr and_or() {
        AndOr result;
        result.pipelines.push_back(pipeline());
        while (is_op("&&") || is_op("||")) {
            result.operators.push_back(peek().op); ++at;
            while (is_op(";")) {   // a newline may follow && and ||
                if (tokens[at].kind == Token::Kind::op && tokens[at].op == ";") ++at;
            }
            result.pipelines.push_back(pipeline());
        }
        return result;
    }
    Pipeline pipeline() {
        Pipeline result;
        if (peek().kind == Token::Kind::word && peek().word.plain("!")) { result.negate = true; ++at; }
        result.commands.push_back(command());
        while (is_op("|")) { ++at; while (is_op(";")) ++at; result.commands.push_back(command()); }
        return result;
    }
    Command command() {
        static const std::array<std::string_view, 17> reserved{"if", "then", "else", "elif", "fi", "case", "esac", "for",
            "while", "until", "do", "done", "in", "function", "{", "}", "[["};
        Command result;
        if (peek().kind == Token::Kind::word && peek().word.plain("{")) {
            if (depth == 64) throw SyntaxError{"command groups nested too deeply"};
            ++at;
            ++depth;
            result.group = std::make_shared<Script>(script());
            --depth;
        }
        bool assignments = true;
        for (;;) {
            const auto& token = peek();
            if (token.kind == Token::Kind::io_number) {
                Redirect redirect; redirect.fd = token.number; redirect.op = token.op; ++at;
                if (peek().kind != Token::Kind::word) throw SyntaxError{"missing redirection target after '" + redirect.op + "'"};
                redirect.target = peek().word; ++at;
                result.redirects.push_back(std::move(redirect));
                continue;
            }
            if (token.kind != Token::Kind::word) break;
            if (result.group) throw SyntaxError{"unexpected word after command group"};
            const auto& word = token.word;
            if (result.words.empty()) {
                for (const auto name : reserved)
                    if (word.plain(name)) throw SyntaxError{"shell control structure '" + std::string(name) + "' is not supported"};
            }
            if (assignments && !word.parts.empty() && word.parts[0].kind == Part::Kind::literal && !word.parts[0].quoted) {
                const auto& head = word.parts[0].text;
                const auto equals = head.find('=');
                if (equals != std::string::npos && equals > 0 && name_start(head[0]) &&
                    std::all_of(head.begin(), head.begin() + static_cast<std::ptrdiff_t>(equals), name_char)) {
                    Word value = word;
                    value.parts[0].text = head.substr(equals + 1);
                    result.assignments.emplace_back(head.substr(0, equals), std::move(value));
                    ++at;
                    continue;
                }
            }
            assignments = false;
            result.words.push_back(word);
            ++at;
        }
        if (!result.group && result.words.empty() && result.assignments.empty() && result.redirects.empty())
            throw SyntaxError{"missing command before " + describe(peek())};
        return result;
    }
    std::vector<Token> tokens;
    std::size_t at{};
    unsigned depth{};
};

Script parse(std::string_view text) { return Parser(Lexer(text).tokens()).script(); }

// ---- execution ---------------------------------------------------------------------------------
struct Slot {
    host::Handle handle;
    std::uint64_t flags{};   // Darwin open and status flags
    std::shared_ptr<void> owner;   // closes a handle this shell opened
    // A socket descriptor (a Node parent's stdio is a socket pair): how it
    // was handed over; `handle` is the socket imported here.
    std::shared_ptr<const ChildFd> socket;
    std::shared_ptr<ShellTerminal> terminal{};
    std::shared_ptr<OpenFileStatus> status{};

    bool readable() const { return (flags & 3) == 0 || (flags & 3) == 2; }
    bool writable() const { return (flags & 3) == 1 || (flags & 3) == 2; }
    std::uint64_t open_flags() const {
        return status ? (flags & ~std::uint64_t{4 | 8}) | status->load() : flags;
    }
};
using FdTable = std::map<int, Slot>;

std::shared_ptr<void> own(host::Handle handle) {
    return std::shared_ptr<void>(reinterpret_cast<void*>(handle.value), [](void* value) {
        if (value) host::close(host::Handle{reinterpret_cast<std::uintptr_t>(value)});
    });
}

Slot opened_slot(host::Handle handle, std::uint64_t flags) {
    return Slot{handle, flags, own(handle), {}, {},
                std::make_shared<OpenFileStatus>(static_cast<std::uint32_t>(flags))};
}

// A descriptor handed over in the launch specification: a host handle
// value, or a socket opened here from its export (the handle is closed with
// the slot's owner).
std::optional<Slot> launch_slot(const ChildFd& fd) {
    if (fd.kind == ChildFdKind::handle)
        return Slot{host::Handle{static_cast<std::uintptr_t>(fd.handle)}, fd.flags, {}, {}, {}, std::move(fd.status)};
    host::OwnedHandle attributes(host::Handle{static_cast<std::uintptr_t>(fd.terminal_section)});
    if (fd.kind != ChildFdKind::socket || !host::net::initialize()) return std::nullopt;
    const auto imported = host::net::import_socket(fd.blob);
    if (!imported) return std::nullopt;
    auto described = std::make_shared<ChildFd>(fd);
    described->blob.clear();
    described->handle = static_cast<std::uint64_t>(imported->value);
    // A shell may pass this endpoint on to another program. Hold the
    // inherited attributes for the same lifetime as the socket, even for
    // a master (which has no slave line editor).
    const auto owner = std::shared_ptr<void>(reinterpret_cast<void*>(imported->value), [section = attributes.release()](void* value) {
        host::net::close_socket(host::Handle{reinterpret_cast<std::uintptr_t>(value)});
        host::close(section);
    });
    auto tty = fd.terminal && !fd.terminal_master ? std::make_shared<ShellTerminal>(fd.terminal - 1) : nullptr;
    // The transport is duplex, but each slave open has its own access mode
    // and O_NONBLOCK. Ordinary sockets and PTY masters stay duplex.
    return Slot{*imported, tty ? fd.flags : 2U, owner, std::move(described), std::move(tty)};
}

// Wait on the nonblocking transport unless this slave open requested O_NONBLOCK.
bool socket_ready(const Slot& slot, std::uint16_t events) {
    if (slot.terminal && (slot.flags & 4)) return false;
    const auto ready = host::net::ready(slot.handle, events, 1'000'000'000ULL);
    return ready && !(*ready & (host::net::ready_error | host::net::ready_invalid));
}

host::Result<std::size_t> read_slot(const Slot& slot, host::Bytes buffer) {
    if (slot.socket) return host::net::receive(slot.handle, buffer);
    if ((slot.open_flags() & 4) && host::files::kind(slot.handle) == host::files::Kind::pipe) {
        const auto available = host::files::pipe_available(slot.handle);
        if (!available) {
            if (available.error() == host::Error::broken_pipe) return std::size_t{0};
            return available.error();
        }
        if (!*available) return host::Error::would_block;
        buffer = buffer.first(std::min(buffer.size(), *available));
    }
    return host::files::read(slot.handle, buffer);
}

bool write_all(const Slot& slot, std::string_view text) {
    if (!slot.writable()) return false;
    // Built-in tools use the transported socket directly, outside the
    // guest's write(2) path. Apply normal slave output mapping here.
    std::string mapped;
    if (slot.terminal && slot.terminal->map_newlines() && text.find('\n') != text.npos) {
        for (const char c : text) {
            if (c == '\n') mapped += '\r';
            mapped += c;
        }
        text = mapped;
    }
    while (!text.empty()) {
        const auto chunk = std::as_bytes(std::span(text.data(), std::min<std::size_t>(text.size(), 1U << 20)));
        const auto written = slot.socket ? host::net::send(slot.handle, chunk) :
            (slot.open_flags() & 8) && host::files::kind(slot.handle) == host::files::Kind::file
                ? host::files::write_append(slot.handle, chunk) : host::files::write(slot.handle, chunk);
        if (slot.socket && !written && written.error() == host::Error::would_block) {
            if (!socket_ready(slot, host::net::ready_writable)) return false;
            continue;
        }
        if (!written || !*written) return false;
        text.remove_prefix(*written);
    }
    return true;
}

// Both /bin/echo and the shell builtin take their arguments literally.
std::string echo_output(const std::vector<std::string>& argv) {
    const bool newline = argv.size() < 2 || argv[1] != "-n";
    const std::size_t first = newline ? 1 : 2;
    std::string text;
    for (std::size_t i = first; i < argv.size(); ++i) {
        if (i > first) text += ' ';
        text += argv[i];
    }
    if (newline) text += '\n';
    return text;
}

template<class T>
bool decimal(std::string_view input, T& result) {
    if (input.empty()) return false;
    if (input.front() == '+' && input.size() > 1 && input[1] != '-') input.remove_prefix(1);
    const auto end = input.data() + input.size();
    const auto parsed = std::from_chars(input.data(), end, result);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

// A malformed test is distinct from a valid, false predicate.
std::optional<bool> predicate(std::span<const std::string> args) {
    bool invert = false;
    while (args.size() > 1 && args[0] == "!" && !(args.size() == 3 && (args[1] == "=" || args[1] == "!="))) {
        invert = !invert;
        args = args.subspan(1);
    }
    if (args.empty()) return false;
    if (args.size() == 1) return invert != !args[0].empty();
    if (args.size() == 2) {
        if (args[0] == "-n") return invert != !args[1].empty();
        if (args[0] == "-z") return invert != args[1].empty();
    }
    if (args.size() != 3) return std::nullopt;
    const auto& op = args[1];
    if (op == "=" || op == "==") return invert != (args[0] == args[2]);
    if (op == "!=") return invert != (args[0] != args[2]);
    std::int64_t left{}, right{};
    if (!decimal(args[0], left) || !decimal(args[2], right)) return std::nullopt;
    if (op == "-eq") return invert != (left == right);
    if (op == "-ne") return invert != (left != right);
    if (op == "-lt") return invert != (left < right);
    if (op == "-le") return invert != (left <= right);
    if (op == "-gt") return invert != (left > right);
    if (op == "-ge") return invert != (left >= right);
    return std::nullopt;
}

std::optional<std::uint32_t> signal_number(std::string_view name) {
    std::uint32_t number{};
    if (decimal(name, number) && number <= 31) return number;
    static constexpr std::array<std::string_view, 31> names{
        "HUP", "INT", "QUIT", "ILL", "TRAP", "ABRT", "EMT", "FPE", "KILL", "BUS", "SEGV", "SYS", "PIPE",
        "ALRM", "TERM", "URG", "STOP", "TSTP", "CONT", "CHLD", "TTIN", "TTOU", "IO", "XCPU", "XFSZ",
        "VTALRM", "PROF", "WINCH", "INFO", "USR1", "USR2"};
    std::string upper(name);
    for (auto& c : upper) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    if (upper.starts_with("SIG")) upper.erase(0, 3);
    const auto found = std::find(names.begin(), names.end(), upper);
    if (found == names.end()) return std::nullopt;
    return static_cast<std::uint32_t>(found - names.begin()) + 1;
}

template<class Consumer>
bool read_chunks(const Slot& slot, Consumer consume) {
    if (!slot.readable()) return false;
    std::array<std::byte, 65536> buffer{};
    for (;;) {
        const auto count = read_slot(slot, buffer);
        if (slot.socket && !count && count.error() == host::Error::would_block) {
            if (!socket_ready(slot, host::net::ready_readable)) return false;
            continue;
        }
        if (!count) return false;
        if (!*count) return true;
        if (!consume(std::string_view(reinterpret_cast<const char*>(buffer.data()), *count))) return false;
    }
}

class Shell {
public:
    Shell(const ChildLaunch& launch, std::vector<std::string> options) : launch_options(std::move(options)) {
        env = launch.envp;
        cwd = launch.cwd.empty() ? std::filesystem::current_path() : launch.cwd;
        pid = launch.pid ? launch.pid : host::process::current_pid();
        ppid = launch.ppid; pgid = launch.pgid ? launch.pgid : pid; sid = launch.sid ? launch.sid : pid;
        umask = launch.umask; ignored = launch.ignored_signals;
        blocked = launch.signal_mask;
        resource_limits = launch.resource_limits;
        subsystem_root_path = launch.subsystem_root_path;
        for (const auto& fd : launch.fds)
            if (auto slot = launch_slot(fd)) fds[fd.fd] = std::move(*slot);
        exec_environment.main_executable = launch.host_program;
        exec_environment.host_environment = host::process::environment_block();
        exec_environment.map_path = [this](std::string_view value) { return map(value); };
        if (launch.tool == "sh" || launch.tool == "sleep" || launch.start_suspended) {
            process_tree::Record record;
            record.pid = pid; record.ppid = ppid; record.pgid = pgid; record.sid = sid;
            record.path = launch.guest_program;
            record.cwd = guest_path_string(cwd);
            if (launch.tool == "sh") set_variable("PWD", record.cwd);
            static_cast<void>(process_tree::publish(std::move(record)));
            process_tree::publish_signal_masks(blocked & ~((1U << 8) | (1U << 16)), ignored);
            if (ppid > 1) parent_generation = process_tree::pidversion(ppid);
            await_spawn_resume(launch);
        }
    }

    std::vector<std::string> positional;   // $0, $1, ...
    bool errexit{};

    std::shared_ptr<ShellTerminal> terminal_input() const {
        const auto input = fds.find(0);
        return input == fds.end() ? nullptr : input->second.terminal;
    }

    int interactive() {
        std::string line;
        bool prompt = true;
        for (;;) {
            const auto input = fds.find(0);
            if (input == fds.end()) return status;
            // Read only the current command. A child may need the bytes
            // following its newline on this very same descriptor.
            const auto& slot = input->second;
            if (!slot.readable()) { diagnose("standard input: bad file descriptor"); return 1; }
            // A preceding exec with only redirections may have changed fd 0.
            const auto& tty = slot.terminal;
            if (prompt) {
                if (tty) tty->begin_edit();
                output(2, variable("PS1").value_or("$ "));
                prompt = false;
            }
            std::byte byte{};
            const std::span buffer(&byte, 1);
            const auto count = read_slot(slot, buffer);
            if (slot.socket && !count && count.error() == host::Error::would_block) {
                if (!socket_ready(slot, host::net::ready_readable)) return 1;
                continue;
            }
            if (!count || !*count) {
                if (tty) tty->end_edit();
                if (!count) return 1;
                return line.empty() ? status : run_script(line);
            }
            const char c = static_cast<char>(byte);
            if (c == '\003') {
                line.clear(); status = 130;
                if (tty) output(2, "^C\n");
                prompt = true;
                continue;
            }
            if (c == '\004' && line.empty()) return status;
            if (c == '\b' || c == '\x7f' || c == '\025') {
                while (!line.empty()) {
                    // Erase one UTF-8 character, or the whole line on ^U.
                    auto start = line.size() - 1;
                    while (start && (static_cast<unsigned char>(line[start]) & 0xc0) == 0x80) --start;
                    line.resize(start);
                    if (tty) output(2, "\b \b");
                    if (c != '\025') break;
                }
                continue;
            }
            if (c != '\r' && c != '\n' && c != '\004') {
                if (!c) continue;
                if (line.size() == 1024 * 1024) { diagnose("command line too long"); return 2; }
                line += c;
                if (tty) output(2, std::string_view(&c, 1));
                continue;
            }
            if (tty) {
                output(2, "\n");
                tty->end_edit(); // child programs see the original terminal settings
            }
            try { status = execute(parse(line)); }
            catch (const ExitRequest& request) { return request.status; }
            catch (const SyntaxError& error) { diagnose(error.message); status = 2; }
            catch (const ProcessError& error) { diagnose(error.what()); status = 1; }
            line.clear();
            prompt = true;
        }
    }

    int run_script(std::string_view text) {
        Script script;
        try { script = parse(text); }
        catch (const SyntaxError& error) { diagnose(error.message); return 2; }
        try { return execute(script); }
        catch (const SyntaxError& error) { diagnose(error.message); return 2; }
        catch (const ExitRequest& request) { return request.status; }
    }
    // The tools' own output and the script read from standard input.
    bool output(int fd, std::string_view text) { return write_to(fds, fd, text); }
    template<class Consumer>
    bool standard_input(Consumer consume) {
        const auto found = fds.find(0);
        return found != fds.end() && read_chunks(found->second, consume);
    }
    void diagnose(std::string_view message) {
        const auto found = fds.find(2);
        if (found != fds.end()) write_all(found->second, "sh: " + std::string(message) + "\n");
    }
    std::filesystem::path map(std::string_view value) {
#ifdef _WIN32
        if (value == "/dev/null") return std::filesystem::path(L"NUL");
#endif
        auto result = utf8_path(value).lexically_normal();
        if (value.find('\\') != std::string_view::npos) throw ProcessError(22, std::string(value) + ": invalid guest path");
        if (result.has_root_directory() && !result.has_root_name()) {
            const auto normalized = std::string(value);
            if (normalized == "/tmp" || normalized.starts_with("/tmp/")) {
                result = std::filesystem::temp_directory_path();
                if (normalized.size() > 5) result /= utf8_path(normalized.substr(5));
            } else if (normalized.starts_with("/Volumes/") && normalized.size() >= 10) {
                std::string native{normalized[9], ':', '/'};
                if (normalized.size() > 11) native += normalized.substr(11);
                result = utf8_path(native);
            } else if (auto in_root = guest_root_host_path(text_of(result))) {
                result = std::move(*in_root);
            } else result = cwd.root_path() / result.relative_path();
        }
        if (result.is_relative()) result = cwd / result;
        return result.lexically_normal();
    }

    std::filesystem::path ordinary_path([[maybe_unused]] const std::filesystem::path& normalized, const std::string& guest) {
#ifdef _WIN32
        if (guest.starts_with("/Volumes/") && (guest.size() < 10 || (guest.size() > 10 && guest[10] != '/') ||
            !((guest[9] >= 'A' && guest[9] <= 'Z') || (guest[9] >= 'a' && guest[9] <= 'z'))))
            throw ProcessError(2, "invalid volume");
        const bool temporary = guest_root_mapping().host_generic.empty() && (guest == "/var/tmp" || guest.starts_with("/var/tmp/"));
        return resolve_alchemy_root_case(map(temporary ? std::string_view(guest).substr(4) : std::string_view(guest)));
#else
        return guest_root_host_path(guest).value_or(normalized);
#endif
    }

    // gencat reads the old catalog before deciding whether to create a
    // new file or update it. An absent optional file is distinct from a
    // file we cannot read or one the compiler does not understand.
    std::optional<Slot> catalog_file(const std::string& name, host::files::Create create, bool optional = false) {
        using namespace host::files;
        const auto operand = utf8_path(name);
        if (name.empty() || name.find('\\') != name.npos || operand.has_root_name()) throw ProcessError(22, "invalid path");
        const auto normalized = (utf8_path(logical_cwd()) / operand).lexically_normal();
        const auto guest = text_of(normalized);
        if (guest_system_path(guest) || virtual_program(guest, exec_environment) || guest.starts_with("/dev/"))
            throw ProcessError(45, "expected a regular file");
        const auto path = ordinary_path(normalized, guest);
        if (libsystem::symlink_record(path) || (installed_link_count() && installed_link(path)))
            throw ProcessError(45, "virtual link is not a regular file");
        const auto native = path_utf8(path);
        const bool writing = create != Create::open_existing;
        if (create == Create::create_new && libsystem::immutable_creation_parent(path))
            throw ProcessError(1, "immutable parent directory");
        if (const auto info = metadata(native)) {
            if (info->directory) throw ProcessError(21, "is a directory");
            const auto shift = exec_environment.user_id == 1000 ? 6 : exec_environment.group_id == 1000 ? 3 : 0;
            if (const auto mode = info->recorded.permissions; mode && exec_environment.user_id &&
                !((*mode >> shift) & (writing ? 2 : 4))) throw ProcessError(13, "permission denied");
        }
        const auto file = host::files::open(native, writing ? Access::write : Access::read, create);
        if (optional && !file && file.error() == host::Error::not_found) return {};
        if (!file) throw ProcessError(libsystem::darwin_file_errno(file.error()), writing ? "cannot write file" : "cannot read file");
        auto slot = opened_slot(*file, writing ? 1 : 0);
        if (host::files::kind(slot.handle) != Kind::file) throw ProcessError(45, "expected a regular file");
        return slot;
    }

    struct Listing {
        std::string name;
        std::filesystem::path directory; // empty for non-directories
        bool root{}, unreadable{};
    };
    std::uint32_t inspect_listing(Listing& item, bool physical) {
        using namespace libsystem::darwin;
        if (item.name.empty()) return enoent;
        const auto operand = utf8_path(item.name);
        if (item.name.find('\\') != std::string::npos || operand.has_root_name()) return einval;
        const bool require_directory = !operand.has_filename() || operand.filename() == "." || operand.filename() == "..";
        auto normalized = (utf8_path(logical_cwd()) / operand).lexically_normal();
        if (normalized.has_relative_path() && !normalized.has_filename()) normalized = normalized.parent_path();
        const auto guest = text_of(normalized);
        item.root = guest == "/";
        std::filesystem::path path;
        if (guest_system_path(guest)) {
            if (libsystem::system_directory(guest) != libsystem::SystemDirectory::none) {
                item.directory = normalized;
                return 0;
            }
            if (guest == libsystem::system_version_path) return require_directory ? enotdir : 0;
            constexpr std::string_view fonts = "/System/Library/Fonts";
            if (guest != fonts && !guest.starts_with("/System/Library/Fonts/")) return enoent;
            const auto& base = libsystem::host_fonts_directory();
            if (!base) return enoent;
            path = *base;
            if (guest.size() > fonts.size()) path /= utf8_path(guest.substr(fonts.size() + 1));
        } else if (virtual_program(guest, exec_environment) || guest == "/dev/null" ||
                   guest == "/dev/random" || guest == "/dev/urandom") {
            return require_directory ? enotdir : 0;
        } else {
#ifdef _WIN32
            if (guest == "/Volumes" && !guest_root_mapping().host_generic.empty()) {
                item.directory = normalized;
                return 0;
            }
#endif
            path = ordinary_path(normalized, guest);
        }
        // Only command-line operands can follow a directory link. Entries
        // from the shared readdir snapshot always retain their own d_type.
        if (libsystem::symlink_record(path)) return require_directory ? enoent : 0;
        bool follow = require_directory || !physical;
        if (!follow && installed_link_count() && installed_link(path)) return 0;
        const auto native = path_utf8(path);
        auto info = host::files::metadata(native, follow);
        if (!info && follow && !require_directory) {
            follow = false;   // a dangling link still has a name of its own
            info = host::files::metadata(native, false);
        }
        if (!info) return libsystem::darwin_file_errno(info.error());
        if (!info->directory || (!follow && info->symlink)) return require_directory ? enotdir : 0;
        item.directory = std::move(path);
        const auto shift = exec_environment.user_id == 1000 ? 6 : exec_environment.group_id == 1000 ? 3 : 0;
        if (const auto permissions = info->recorded.permissions; permissions && exec_environment.user_id)
            item.unreadable = !((*permissions >> shift) & 4);
        return 0;
    }

private:
    struct ExitRequest { int status; };

    static std::string text_of(const std::filesystem::path& value) {
        const auto bytes = value.generic_u8string();
        return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    }
    std::optional<std::string> variable(std::string_view name) const {
        if (name == "?") return std::to_string(status);
        if (name == "$") return std::to_string(pid);
        if (name == "PPID") return std::to_string(ppid);
        if (name == "#") return std::to_string(positional.empty() ? 0 : positional.size() - 1);
        if (name.size() == 1 && name[0] >= '0' && name[0] <= '9') {
            const auto index = static_cast<std::size_t>(name[0] - '0');
            if (index < positional.size()) return positional[index];
            return std::nullopt;
        }
        if (name == "@" || name == "*") {
            std::string joined;
            for (std::size_t i = 1; i < positional.size(); ++i) { if (i > 1) joined += ' '; joined += positional[i]; }
            return joined;
        }
        for (const auto& entry : env)
            if (entry.size() > name.size() && entry.compare(0, name.size(), name) == 0 && entry[name.size()] == '=') return entry.substr(name.size() + 1);
        return std::nullopt;
    }
    // Expands a word into fields (unquoted parameter values split on blanks).
    std::vector<std::string> expand(const Word& word) const {
        std::vector<std::string> fields;
        std::string current;
        bool have = false;
        for (const auto& part : word.parts) {
            if (part.kind == Part::Kind::literal) { current += part.text; have = have || !part.text.empty() || part.quoted; continue; }
            if (part.text == "@" && part.quoted) {
                // "$@": one field per positional parameter.
                for (std::size_t i = 1; i < positional.size(); ++i) {
                    current += positional[i];
                    if (i + 1 < positional.size()) { fields.push_back(current); current.clear(); }
                    have = true;
                }
                continue;
            }
            auto value = variable(part.text);
            if (part.has_fallback && (!value || (part.fallback_if_empty && value->empty()))) value = part.fallback;
            const auto text = value.value_or("");
            if (part.quoted) { current += text; have = true; continue; }
            std::size_t start = 0;
            while (start <= text.size()) {
                const auto blank = text.find_first_of(" \t\n", start);
                const auto piece = text.substr(start, blank == std::string::npos ? std::string::npos : blank - start);
                current += piece;
                if (!piece.empty()) have = true;
                if (blank == std::string::npos) break;
                if (have) { fields.push_back(current); current.clear(); have = false; }
                start = blank + 1;
            }
        }
        if (have || word.any_quoted) fields.push_back(current);
        return fields;
    }
    std::string expand_one(const Word& word) const {
        auto fields = expand(word);
        std::string result;
        for (std::size_t i = 0; i < fields.size(); ++i) { if (i) result += ' '; result += fields[i]; }
        return result;
    }

    int execute(const Script& script) {
        for (const auto& list : script) {
            status = run_and_or(list);
        }
        return status;
    }
    int run_and_or(const AndOr& list) {
        auto result = run_pipeline(list.pipelines[0]);
        for (std::size_t i = 0; i < list.operators.size(); ++i) {
            status = result;
            if ((list.operators[i] == "&&") == (result == 0)) result = run_pipeline(list.pipelines[i + 1]);
        }
        if (errexit && result != 0 && list.operators.empty()) throw ExitRequest{result};
        return result;
    }

    int run_pipeline(const Pipeline& pipeline) {
        int result = 0;
        if (pipeline.commands.size() == 1) result = run_command(pipeline.commands[0], fds, false);
        else {
            // Stages run at once. Each stage gets its own shell variables,
            // descriptor table and working directory, including brace groups.
            std::vector<FdTable> tables(pipeline.commands.size(), fds);
            for (std::size_t i = 0; i + 1 < pipeline.commands.size(); ++i) {
                const auto pipe = host::files::create_pipe();
                if (!pipe) throw ProcessError(5, "pipe creation failed");
                tables[i][1] = opened_slot(pipe->write, 1);
                tables[i + 1][0] = opened_slot(pipe->read, 0);
            }
            std::vector<std::thread> threads;
            std::vector<int> results(pipeline.commands.size());
            for (std::size_t i = 0; i < pipeline.commands.size(); ++i) {
                threads.emplace_back([&, i] {
                    try {
                        Shell stage(*this);
                        stage.pipeline_stage = true;
                        stage.exec_environment.map_path = [&stage](std::string_view path) { return stage.map(path); };
                        stage.fds = std::move(tables[i]);
                        results[i] = stage.run_command(pipeline.commands[i], stage.fds, true);
                    }
                    catch (const ExitRequest& request) { results[i] = request.status; }
                    catch (const SyntaxError& error) { diagnose(error.message); results[i] = 2; }
                    catch (const std::exception& error) { diagnose(error.what()); results[i] = 2; }
                    tables[i].clear();   // close this stage's pipe ends so its neighbours see EOF
                });
            }
            for (auto& thread : threads) thread.join();
            result = results.back();
        }
        return pipeline.negate ? (result == 0 ? 1 : 0) : result;
    }

    void apply_redirects(const std::vector<Redirect>& redirects, FdTable& table) {
        for (const auto& redirect : redirects) {
            const auto target = expand_one(redirect.target);
            if (redirect.op == ">&" || redirect.op == "<&") {
                if (target == "-") { table.erase(redirect.fd); continue; }
                if (target.empty() || !std::all_of(target.begin(), target.end(), [](char c) { return c >= '0' && c <= '9'; }))
                    throw SyntaxError{"redirection " + redirect.op + target + " needs a descriptor number"};
                int source{};
                if (!decimal(target, source)) throw ProcessError(9, target + ": bad file descriptor");
                const auto found = table.find(source);
                if (found == table.end() || (redirect.op == "<&" ? !found->second.readable() : !found->second.writable()))
                    throw ProcessError(9, target + ": bad file descriptor");
                table[redirect.fd] = found->second;
                continue;
            }
            using host::files::Access;
            using host::files::Create;
            auto access = Access::read;
            auto create = Create::open_existing;
            std::uint64_t flags = 0;
            if (redirect.op == ">" || redirect.op == ">|") { access = Access::write; create = Create::create_or_truncate; flags = 1; }
            else if (redirect.op == ">>") { access = Access::write; create = Create::open_or_create; flags = 1 | 8; }
            else if (redirect.op == "<>") { access = Access::read_write; create = Create::open_or_create; flags = 2; }
            if (target == "/dev/null") {
                const auto handle = host::files::open_null(access);
                if (!handle) throw ProcessError(5, target + ": cannot open");
                table[redirect.fd] = opened_slot(*handle, flags & ~std::uint64_t{8});
                continue;
            }
            // A directory is not a redirection target (the host could open one).
            const auto host = map(target);
            std::error_code status_error;
            if (std::filesystem::is_directory(host, status_error)) throw ProcessError(2, target + ": cannot open");
            if (create != Create::open_existing && libsystem::immutable_creation_parent(host))
                create = create == Create::create_or_truncate ? Create::truncate_existing : Create::open_existing;
            const auto native = host.u8string();
            const auto handle = host::files::open(std::string(reinterpret_cast<const char*>(native.data()), native.size()), access, create);
            if (!handle) throw ProcessError(2, target + ": cannot open");
            table[redirect.fd] = opened_slot(*handle, flags);
        }
    }

    int wait_for(SpawnedProcess child) {
        const std::array processes{host::Handle{reinterpret_cast<std::uintptr_t>(child.process)}};
        static_cast<void>(host::sync::wait_any(processes, std::nullopt));
        const auto code = host::process::exit_code(processes[0]).value_or(0);
        host::close(processes[0]);
        const auto value = darwin_wait_status(code);
        return (value & 0x7f) ? 128 + static_cast<int>(value & 0x7f) : static_cast<int>((value >> 8) & 0xff);
    }

    int read_fields(const FdTable& table, std::span<const std::string> args, std::string_view separators) {
        const bool raw = !args.empty() && args[0] == "-r";
        if (raw) args = args.subspan(1);
        if (!args.empty() && args[0] == "--") args = args.subspan(1);
        for (const auto& name : args) {
            if (name.empty() || !name_start(name.front()) || !std::all_of(name.begin() + 1, name.end(), name_char)) {
                write_to(table, 2, "sh: read: invalid variable name\n");
                return 2;
            }
        }
        const auto input = table.find(0);
        if (input == table.end() || !input->second.readable()) return 1;
        const auto& slot = input->second;
        // Consume only one logical line. A second read or an external child
        // must still see everything after its newline.
        std::string line;
        std::vector<bool> escaped;
        bool quote{}, terminated{};
        for (;;) {
            std::byte byte{};
            const auto buffer = std::span(&byte, 1);
            const auto count = read_slot(slot, buffer);
            if (slot.socket && !count && count.error() == host::Error::would_block) {
                if (!socket_ready(slot, host::net::ready_readable)) return 1;
                continue;
            }
            if (!count || !*count) break;
            const auto c = static_cast<char>(byte);
            if (!c) continue;
            if (c == '\n') {
                if (quote) { quote = false; continue; }
                terminated = true;
                break;
            }
            if (!raw && !quote && c == '\\') { quote = true; continue; }
            if (line.size() == 1024 * 1024) { write_to(table, 2, "sh: read: line too long\n"); return 1; }
            line += c;
            escaped.push_back(quote);
            quote = false;
        }
        if (args.empty()) set_variable("REPLY", line);
        const auto delimiter = [&](std::size_t i) { return !escaped[i] && separators.find(line[i]) != separators.npos; };
        const auto blank = [&](std::size_t i) { return delimiter(i) && (line[i] == ' ' || line[i] == '\t' || line[i] == '\n'); };
        std::size_t start = 0, end = line.size();
        while (end && blank(end - 1)) --end;
        for (std::size_t index = 0; index < args.size(); ++index) {
            while (start < end && blank(start)) ++start;
            auto stop = start;
            // The final variable gets all remaining fields and their separators.
            if (index + 1 == args.size()) stop = end;
            else while (stop < end && !delimiter(stop)) ++stop;
            set_variable(args[index], std::string_view(line).substr(start, stop - start));
            start = stop;
            while (start < end && blank(start)) ++start;
            if (start < end && delimiter(start)) ++start;
        }
        return terminated ? 0 : 1;
    }

    int send_signal(const FdTable& table, std::span<const std::string> args) {
        std::optional<std::uint32_t> number = 15;  // SIGTERM
        if (args.size() >= 2 && args[0] == "-s") {
            number = signal_number(args[1]);
            args = args.subspan(2);
        } else if (!args.empty() && args[0].starts_with('-') && args[0] != "--") {
            number = signal_number(std::string_view(args[0]).substr(1));
            args = args.subspan(1);
        }
        if (!args.empty() && args[0] == "--") args = args.subspan(1);
        if (!number || args.empty()) { write_to(table, 2, "sh: kill: invalid signal or missing pid\n"); return 2; }
        const auto signal = *number;
        int result = 0;
        for (const auto& arg : args) {
            std::uint32_t target{};
            if (decimal(arg, target) && target) {
                if (target == pid) {
                    if (!signal || signal == 16 || signal == 19 || signal == 20 || signal == 23 || signal == 28 || signal == 29)
                        continue;   // existence check or ignored by default
                    if (signal != 9 && signal != 17 && ((ignored | blocked) & (1U << (signal - 1)))) continue;
                    if (signal != 17 && signal != 18 && signal != 21 && signal != 22)
                        throw ExitRequest{static_cast<int>(child_signal_exit_marker | signal)};
                } else if (target == ppid && process_tree::signal_parent(parent_generation, signal)) continue;
            }
            write_to(table, 2, "sh: kill: unavailable target or unsupported signal\n");
            result = 1;
        }
        return result;
    }

    int run_command(const Command& command, FdTable& base, bool in_pipeline) {
        FdTable table = base;
        std::vector<std::string> argv;
        for (const auto& word : command.words) for (auto& field : expand(word)) argv.push_back(std::move(field));
        std::vector<std::pair<std::string, std::string>> assignments;
        for (const auto& [name, value] : command.assignments) assignments.emplace_back(name, expand_one(value));
        try { apply_redirects(command.redirects, table); }
        catch (const ProcessError& error) { write_to(table, 2, std::string("sh: ") + error.what() + "\n"); return 1; }
        if (command.group) {
            // A brace group runs in this shell. Only its redirections are local.
            struct Restore {
                FdTable& active;
                FdTable saved;
                ~Restore() { active = std::move(saved); }
            } restore{fds, std::exchange(fds, std::move(table))};
            return execute(*command.group);
        }
        if (argv.empty()) {
            for (const auto& [name, value] : assignments) set_variable(name, value);
            return 0;
        }
        const auto& name = argv[0];
        // Built-ins.
        if (name == ":" || name == "true") return 0;
        if (name == "false") return 1;
        if (name == "exit") {
            const int code = argv.size() > 1 ? std::atoi(argv[1].c_str()) & 0xff : status;
            if (in_pipeline) return code;
            throw ExitRequest{code};
        }
        if (name == "echo") return write_to(table, 1, echo_output(argv)) ? 0 : 1;
        if (name == "kill") return send_signal(table, std::span<const std::string>(argv).subspan(1));
        if (name == "read") {
            auto separators = variable("IFS").value_or(" \t\n");
            for (const auto& [key, value] : assignments) if (key == "IFS") separators = value;
            return read_fields(table, std::span<const std::string>(argv).subspan(1), separators);
        }
        if (name == "test" || name == "[") {
            auto args = std::span<const std::string>(argv).subspan(1);
            if (name == "[") {
                if (args.empty() || args.back() != "]") { write_to(table, 2, "sh: [: missing ]\n"); return 2; }
                args = args.first(args.size() - 1);
            }
            if (const auto result = predicate(args)) return *result ? 0 : 1;
            write_to(table, 2, "sh: " + name + ": invalid or unsupported expression\n");
            return 2;
        }
        if (name == "pwd") return write_to(table, 1, logical_cwd() + "\n") ? 0 : 1;
        if (name == "cd") {
            const auto target = argv.size() > 1 ? argv[1] : variable("HOME").value_or("/");
            if (target.empty() || target.find('\\') != target.npos || utf8_path(target).has_root_name()) {
                write_to(table, 2, "sh: cd: " + target + ": invalid guest path\n");
                return 1;
            }
            const auto path = (utf8_path(logical_cwd()) / utf8_path(target)).lexically_normal();
            const auto guest = text_of(path);
            const auto host = map(guest);
            std::error_code error;
            if (!std::filesystem::is_directory(host, error)) { write_to(table, 2, "sh: cd: " + target + ": No such directory\n"); return 1; }
            if (in_pipeline) return 0;
            set_variable("OLDPWD", logical_cwd());
            cwd = host;
            pwd = guest;
            set_variable("PWD", guest);
            if (!pipeline_stage) process_tree::set_cwd(guest);
            return 0;
        }
        if (name == "export" || name == "unset") {
            for (std::size_t i = 1; i < argv.size(); ++i) {
                const auto equals = argv[i].find('=');
                if (name == "unset") { std::erase_if(env, [&](const std::string& item) { return item.starts_with(argv[i] + "="); }); continue; }
                if (equals != std::string::npos) set_variable(argv[i].substr(0, equals), argv[i].substr(equals + 1));
            }
            return 0;
        }
        if (name == "command") {
            // command -v NAME: built-ins print their name, programs their path.
            if (argv.size() != 3 || argv[1] != "-v") { write_to(table, 2, "sh: command: only 'command -v NAME' is supported\n"); return 2; }
            static const std::array<std::string_view, 17> builtins{":", "true", "false", "exit", "echo", "cd", "pwd", "export",
                "unset", "exec", "command", "getconf", "ps", "test", "[", "read", "kill"};
            if (std::find(builtins.begin(), builtins.end(), argv[2]) != builtins.end())
                return write_to(table, 1, argv[2] + "\n") ? 0 : 1;
            try { return write_to(table, 1, search_path(argv[2], env, exec_environment) + "\n") ? 0 : 1; }
            catch (const ProcessError&) { return 1; }
        }
        if (name == "getconf") {
            if (argv.size() == 2 && argv[1] == "ARG_MAX") return write_to(table, 1, "1048576\n") ? 0 : 1;
            write_to(table, 2, "getconf: unsupported variable (Alchemy built-in shell)\n");
            return 1;
        }
        if (name == "ps") {
            // No process list is visible to a guest: only the header.
            return write_to(table, 1, "  PID COMMAND\n") ? 0 : 1;
        }
        bool replace = false;
        if (name == "exec") {
            if (argv.size() == 1) { if (!in_pipeline) fds = table; return 0; }
            argv.erase(argv.begin());
            replace = true;
        }
        static const std::array<std::string_view, 9> unsupported{"set", "shift", "eval", ".", "source",
            "trap", "wait", "printf", "local"};
        if (std::find(unsupported.begin(), unsupported.end(), argv[0]) != unsupported.end())
            throw SyntaxError{"built-in '" + argv[0] + "' is not supported"};
        auto command_env = env;
        for (const auto& [variable_name, value] : assignments) set_in(command_env, variable_name, value);
        SpawnRequest request;
        try {
            const auto path = search_path(argv[0], command_env, exec_environment);
            request.target = resolve_exec(path, argv, command_env, exec_environment, ExecFallback::shell);
        } catch (const ProcessError& error) {
            write_to(table, 2, "sh: " + argv[0] + ": " + (error.error() == 2 ? std::string("command not found") : std::string(error.what())) + "\n");
            return error.error() == 2 ? 127 : 126;
        }
        if (request.target.tool == "env") {
            std::string text;
            for (const auto& entry : command_env) text += entry + "\n";
            const int result = write_to(table, 1, text) ? 0 : 1;
            if (replace && !in_pipeline) throw ExitRequest{result};
            return result;
        }
        request.envp = std::move(command_env);
        request.cwd = cwd;
        request.ppid = replace ? ppid : pid;
        request.pid = replace ? pid : 0;
        request.pgid = pgid; request.sid = sid;
        request.umask = umask; request.ignored_signals = ignored;
        request.resource_limits = resource_limits;
        request.subsystem_root_path = subsystem_root_path;
        request.launch_options = launch_options;
        for (const auto& [fd, slot] : table) {
            ChildFd entry = slot.socket ? *slot.socket : ChildFd{};
            entry.fd = fd; entry.kind = slot.socket ? ChildFdKind::socket : ChildFdKind::handle;
            entry.handle = static_cast<std::uint64_t>(slot.handle.value);
            // Socket transport metadata belongs to the source, including
            // when a redirect made another descriptor refer to that slot.
            if (!slot.socket || slot.terminal) entry.flags = slot.open_flags();
            if (!slot.socket) entry.status = slot.status;
            request.fds.push_back(std::move(entry));
        }
        if (request.target.tool == "sh") request.target.host_program = exec_environment.main_executable;
        int result;
        try { result = wait_for(spawn_child(request)); }
        catch (const ProcessError& error) { write_to(table, 2, "sh: " + argv[0] + ": " + error.what() + "\n"); result = 126; }
        if (replace && !in_pipeline) throw ExitRequest{result};
        return result;
    }

    bool write_to(const FdTable& table, int fd, std::string_view text) {
        const auto found = table.find(fd);
        return found != table.end() && write_all(found->second, text);
    }
    static void set_in(std::vector<std::string>& values, std::string_view name, std::string_view value) {
        const auto entry = std::string(name) + "=" + std::string(value);
        for (auto& item : values) if (item.size() > name.size() && item.compare(0, name.size(), name) == 0 && item[name.size()] == '=') { item = entry; return; }
        values.push_back(entry);
    }
    void set_variable(std::string_view name, std::string_view value) { set_in(env, name, value); }
    std::string logical_cwd() const { return pwd.empty() ? guest_path_string(cwd) : pwd; }

    std::vector<std::string> launch_options;
    ExecEnvironment exec_environment;
    std::vector<std::string> env;
    std::filesystem::path cwd;
    std::string pwd;
    FdTable fds;
    bool pipeline_stage{};
    int status{};
    std::uint32_t pid{}, ppid{}, pgid{}, sid{}, umask{022}, ignored{}, blocked{}, parent_generation{};
    DarwinResourceLimits resource_limits;
    std::string subsystem_root_path;
};

// POSIX gencat input is a sequence of edits to a catalog. Apply every
// source in memory before opening the destination for writing.
class CatalogSource {
public:
    libsystem::catalog::Sets sets;
    std::size_t line{};

    void parse(std::string_view source) {
        line = 0;
        if (source.find('\0') != source.npos) throw SyntaxError{"NUL in message source"};
        std::string logical;
        while (!source.empty()) {
            ++line;
            const auto nl = source.find('\n');
            auto part = source.substr(0, nl);
            source.remove_prefix(nl == source.npos ? source.size() : nl + 1);
            if (part.ends_with('\r')) part.remove_suffix(1);
            logical += part;
            std::size_t slashes = 0;
            while (slashes < part.size() && part[part.size() - slashes - 1] == '\\') ++slashes;
            if (slashes % 2) {
                if (source.empty()) throw SyntaxError{"unfinished continuation"};
                logical.pop_back();
                continue;
            }
            edit(logical);
            logical.clear();
        }
    }

private:
    std::uint32_t current{1};
    char quote{};
    std::size_t edits{};

    static std::string_view trim_left(std::string_view value) {
        const auto start = value.find_first_not_of(" \t");
        return start == value.npos ? std::string_view{} : value.substr(start);
    }
    std::string message(std::string_view text) const {
        const bool quoted = quote && text.starts_with(quote);
        if (quoted) text.remove_prefix(1);
        std::string result;
        while (!text.empty()) {
            auto c = text.front();
            text.remove_prefix(1);
            if (quoted && c == quote) {
                if (!trim_left(text).empty()) throw SyntaxError{"text after closing quote"};
                return result;
            }
            if (c == '\\') {
                if (text.empty()) throw SyntaxError{"unfinished escape"};
                c = text.front();
                text.remove_prefix(1);
                switch (c) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'v': c = '\v'; break;
                case 'b': c = '\b'; break;
                case 'r': c = '\r'; break;
                case 'f': c = '\f'; break;
                case '\\': case '"': break;
                default:
                    if (c == quote) break;
                    if (c < '0' || c > '7') throw SyntaxError{"unsupported escape"};
                    unsigned value = static_cast<unsigned>(c - '0');
                    for (int i = 1; i < 3 && !text.empty() && text.front() >= '0' && text.front() <= '7'; ++i) {
                        value = 8 * value + static_cast<unsigned>(text.front() - '0');
                        text.remove_prefix(1);
                    }
                    if (!value || value > 255) throw SyntaxError{"invalid octal byte"};
                    c = static_cast<char>(value);
                }
            }
            if (result.size() >= 2048) throw SyntaxError{"message exceeds NL_TEXTMAX"};
            result += c;
        }
        if (quoted) throw SyntaxError{"missing closing quote"};
        return result;
    }

    void edit(std::string_view input) {
        input = trim_left(input);
        if (input.empty()) return;
        const auto space = input.find_first_of(" \t");
        const auto key = input.substr(0, space);
        if (key == "$") return;
        const auto rest = space == input.npos ? std::string_view{} : input.substr(space + 1);
        const auto argument = trim_left(rest);
        if (key == "$quote") {
            if (argument.size() > 1) throw SyntaxError{"expected one quote character"};
            quote = argument.empty() ? '\0' : argument.front();
            return;
        }
        std::uint32_t id{};
        if (key == "$set" || key == "$delset") {
            if (!decimal(argument.substr(0, argument.find_first_of(" \t")), id) || !id || id > 255)
                throw SyntaxError{"invalid set number"};
            if (key == "$set") current = id;
            else sets.erase(id);
            return;
        }
        if (!decimal(key, id) || !id || id > 32767) throw SyntaxError{"expected a message number or directive"};
        if (space == input.npos) {
            if (const auto it = sets.find(current); it != sets.end()) it->second.erase(id);
        } else {
            if (++edits > libsystem::catalog::entry_limit) throw SyntaxError{"too many messages"};
            sets[current][id] = message(rest);
        }
    }
};

int gencat_tool(Shell& shell, const std::vector<std::string>& argv) {
    using host::files::Create;
    namespace format = libsystem::catalog;
    const std::size_t first = argv.size() > 1 && argv[1] == "--" ? 2 : 1;
    if (argv.size() <= first + 1 || (first == 1 && argv[first].starts_with('-') && argv[first] != "-")) {
        shell.output(2, "usage: gencat [--] catalog source ...\n");
        return 1;
    }
    CatalogSource source;
    const auto& destination = argv[first];
    auto file = first;
    std::string contents;
    std::size_t budget = format::byte_limit;
    const auto append = [&](std::string_view chunk) {
        if (chunk.size() > budget) throw SyntaxError{"input too large"};
        budget -= chunk.size();
        contents += chunk;
        return true;
    };
    const auto error = [&](const std::string& message) {
        shell.output(2, "gencat: " + argv[file] + (source.line ? ":" + std::to_string(source.line) : "") + ": " + message + "\n");
        return 1;
    };
    try {
        auto create = Create::create_new;
        if (destination != "-") {
            if (const auto existing = shell.catalog_file(destination, Create::open_existing, true)) {
                if (!read_chunks(*existing, append)) return error("cannot read catalog");
                auto decoded = format::decode(contents);
                if (!decoded) return error("invalid catalog");
                source.sets = std::move(*decoded);
                create = Create::truncate_existing;
                budget = format::byte_limit;
            }
        }
        for (file = first + 1; file < argv.size(); ++file) {
            contents.clear();
            source.line = 0;
            const auto& name = argv[file];
            const bool read = name == "-" ? shell.standard_input(append) :
                read_chunks(*shell.catalog_file(name, Create::open_existing), append);
            if (!read) return error("cannot read source");
            source.parse(contents);
        }
        file = first;
        source.line = 0;
        const auto encoded = format::encode(source.sets);
        if (!encoded) return error("empty or oversized catalog");
        const bool written = destination == "-" ? shell.output(1, *encoded) :
            write_all(*shell.catalog_file(destination, create), *encoded);
        return written ? 0 : error("write failed");
    } catch (const SyntaxError& failure) { return error(failure.message); }
    catch (const ProcessError& failure) { return error(failure.what()); }
    catch (const std::filesystem::filesystem_error&) { return error("invalid file path"); }
}

// Non-interactive BSD ls. Sort by guest name, keeping file operands before
// directory groups and retaining the user's original spelling in headers.
int ls_tool(Shell& shell, const std::vector<std::string>& argv) {
    bool hidden{}, dots{}, as_entries{}, physical{}, mark_dirs{}, reverse{};
    std::size_t first = 1;
    for (; first < argv.size(); ++first) {
        const std::string_view option = argv[first];
        if (option == "--") { ++first; break; }
        if (!option.starts_with('-') || option.size() == 1) break;
        for (const char flag : option.substr(1)) {
            switch (flag) {
            case '1': break; // one name per line is the non-tty default
            case 'a': hidden = dots = true; break;
            case 'A': hidden = true; break;
            case 'd': as_entries = true; break;
            case 'P': physical = true; break;
            case 'p': mark_dirs = true; break;
            case 'r': reverse = true; break;
            default:
                shell.output(2, std::string("ls: illegal option -- ") + flag + "\nusage: ls [-1AaPdpr] [file ...]\n");
                return 1;
            }
        }
    }
    int status{};
    const auto diagnose = [&](const std::string& name, std::uint32_t code) {
        using namespace libsystem::darwin;
        const auto reason = code == enoent ? "No such file or directory" : code == enotdir ? "Not a directory" :
            code == eacces ? "Permission denied" : code == eperm ? "Operation not permitted" :
            code == einval ? "Invalid argument" : code == enametoolong ? "File name too long" :
            code == eloop ? "Too many levels of symbolic links" : "Input/output error";
        shell.output(2, "ls: " + name + ": " + reason + "\n");
        status = 1;
    };
    std::vector<Shell::Listing> operands;
    const auto inspect = [&](const std::string& name) {
        Shell::Listing item;
        item.name = name;
        try {
            if (const auto error = shell.inspect_listing(item, physical || as_entries)) diagnose(name, error);
            else operands.push_back(std::move(item));
        } catch (const ProcessError& error) {
            diagnose(name, error.error());
        } catch (const std::filesystem::filesystem_error& error) {
            diagnose(name, libsystem::darwin_file_errno(host::files::error(error.code())));
        }
    };
    if (first >= argv.size()) inspect(".");
    else for (auto index = first; index < argv.size(); ++index) inspect(argv[index]);
    const auto before = [reverse](const auto& a, const auto& b) { return reverse ? a.name > b.name : a.name < b.name; };
    std::sort(operands.begin(), operands.end(), [&](const auto& a, const auto& b) {
        if (!as_entries && a.directory.empty() != b.directory.empty()) return a.directory.empty();
        return before(a, b);
    });
    bool printed{};
    const auto line = [&](const std::string& name, bool directory) {
        printed = true;
        return shell.output(1, name + (directory && mark_dirs && !name.ends_with('/') ? "/\n" : "\n"));
    };
    for (const auto& item : operands) {
        if (as_entries || item.directory.empty()) {
            if (!line(item.name, !item.directory.empty())) return 1;
            continue;
        }
        std::vector<libsystem::DirectoryEntry> entries;
        const auto error = item.unreadable ? libsystem::darwin::eacces :
            libsystem::snapshot_directory(item.directory, item.root, entries);
        if (error) { diagnose(item.name, error); continue; }
        if (argv.size() > first + 1) {
            if (!shell.output(1, (printed ? "\n" : "") + item.name + ":\n")) return 1;
            printed = true;
        }
        if (dots) { entries.push_back({".", 4}); entries.push_back({"..", 4}); }
        std::sort(entries.begin(), entries.end(), before);
        for (const auto& entry : entries) {
            if (!hidden && entry.name.starts_with('.')) continue;
            if (!line(entry.name, entry.type == 4)) return 1;
        }
    }
    return status;
}

// Only report the working directory of a live Alchemy process. The macOS
// VS Code pty host filters the default lsof table with "grep cwd".
int lsof_cwd(Shell& shell, const std::vector<std::string>& argv) {
    std::uint32_t pid = 0;
    std::string_view descriptor, fields;
    const auto usage = [&] {
        shell.output(2, "lsof: supported query: -p PID [-d cwd] [-Fn]\n");
        return 2;
    };
    for (std::size_t i = 1; i < argv.size(); ++i) {
        std::string_view options = argv[i];
        if (options.size() < 2 || options.front() != '-') return usage();
        options.remove_prefix(1);
        while (!options.empty()) {
            const char option = options.front();
            options.remove_prefix(1);
            if (std::string_view("anPlOw").find(option) != std::string_view::npos) continue;
            if (option != 'p' && option != 'd' && option != 'F') return usage();
            if (options.empty()) {
                if (++i == argv.size()) return usage();
                options = argv[i];
            }
            if (option == 'p') {
                const auto end = options.data() + options.size();
                const auto parsed = std::from_chars(options.data(), end, pid);
                if (parsed.ec != std::errc{} || parsed.ptr != end || !pid) return usage();
            } else if (option == 'd') descriptor = options;
            else fields = options;
            break;
        }
    }
    if (!pid || (!descriptor.empty() && descriptor != "cwd") || fields.find_first_not_of("pcfn") != fields.npos)
        return usage();
    const auto record = process_tree::lookup(pid);
    if (!record || record->cwd.empty()) return 1;
    if (fields.empty()) {
        return shell.output(1, "COMMAND PID USER FD TYPE NAME\n" + record->name + " " + std::to_string(pid) +
            " " + std::to_string(record->uid) + " cwd DIR " + record->cwd + "\n") ? 0 : 1;
    }
    std::string response = "p" + std::to_string(pid) + "\n";
    if (fields.find('c') != fields.npos) response += "c" + record->name + "\n";
    response += "fcwd\n";
    if (fields.find('n') != fields.npos) response += "n" + record->cwd + "\n";
    return shell.output(1, response) ? 0 : 1;
}

// Use a steady deadline and participate in guest job control. A SIGSTOP
// during the wait delays exit until SIGCONT, without restarting the timer.
int sleep_tool(Shell& shell, const std::vector<std::string>& argv) {
    const auto usage = [&] { shell.output(2, "usage: sleep seconds\n"); return 1; };
    if (argv.size() != 2 || argv[1].empty()) return usage();
    const auto& input = argv[1];
    double seconds{};
    const auto end = input.data() + input.size();
    const auto parsed = std::from_chars(input.data(), end, seconds);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(seconds) ||
        seconds < 0 || seconds > 2147483647.0) return usage();
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + ceil<steady_clock::duration>(duration<double>(seconds));
    for (;;) {
        process_tree::child_checkpoint();
        const auto now = steady_clock::now();
        if (now >= deadline) return 0;
        std::this_thread::sleep_until(std::min(deadline, now + milliseconds(20)));
    }
}

// Guest build tools use these programs both as direct children and through
// the shell. They must report the guest OS, even when the host isn't Darwin.
int uname_tool(Shell& shell, const std::vector<std::string>& argv) {
    constexpr std::string_view order = "snrvmp";
    std::array<bool, order.size()> selected{};
    const auto usage = [&] { shell.output(2, "usage: uname [-amnoprsv]\n"); return 1; };
    for (std::size_t i = 1; i < argv.size(); ++i) {
        std::string_view option = argv[i];
        if (option == "--" && i + 1 == argv.size()) break;
        if (!option.starts_with('-') || option.size() < 2) return usage();
        for (const char flag : option.substr(1)) {
            if (flag == 'a') {
                std::fill_n(selected.begin(), darwin_utsname.size(), true);
                continue;
            }
            const auto index = order.find(flag == 'o' ? 's' : flag);
            if (index == order.npos) return usage();
            selected[index] = true;
        }
    }
    std::string result;
    for (std::size_t i = 0; i < selected.size(); ++i) {
        if (!selected[i]) continue;
        if (!result.empty()) result += ' ';
        result += i < darwin_utsname.size() ? darwin_utsname[i] : "arm";
    }
    if (result.empty()) result = darwin_utsname.front();
    return shell.output(1, result + "\n") ? 0 : 1;
}

int sw_vers_tool(Shell& shell, const std::vector<std::string>& argv) {
    std::string result;
    if (argv.size() == 1) {
        result = "ProductName:\t\tmacOS\nProductVersion:\t\t";
        result += macos_product_version;
        result += "\nBuildVersion:\t\t";
        result += darwin_build;
    } else if (argv.size() == 2 && argv[1] == "-productName") result = "macOS";
    else if (argv.size() == 2 && argv[1] == "-productVersion") result = macos_product_version;
    else if (argv.size() == 2 && argv[1] == "-buildVersion") result = darwin_build;
    else {
        shell.output(2, "usage: sw_vers [-productName | -productVersion | -buildVersion]\n");
        return 1;
    }
    return shell.output(1, result + "\n") ? 0 : 1;
}

int sysctl_tool(Shell& shell, const std::vector<std::string>& argv) {
    const auto usage = [&] { shell.output(2, "usage: sysctl [-nq] name ...\n"); return 1; };
    bool quiet = false, values_only = false;
    std::size_t i = 1;
    for (; i < argv.size() && argv[i].starts_with('-'); ++i) {
        if (argv[i] == "--") { ++i; break; }
        if (argv[i].size() == 1) return usage();
        for (const char flag : std::string_view(argv[i]).substr(1)) {
            if (flag == 'n') values_only = true;
            else if (flag == 'q') quiet = true;
            else return usage();
        }
    }
    if (i >= argv.size()) return usage();
    int status = 0;
    for (; i < argv.size(); ++i) {
        const auto& name = argv[i];
        const auto value = darwin_sysctl_text(name);
        if (!value) {
            if (!quiet) shell.output(2, "sysctl: unknown or unsupported query '" + name + "'\n");
            status = 1;
            continue;
        }
        if (!shell.output(1, (values_only ? "" : name + ": ") + *value + "\n")) return 1;
    }
    return status;
}

int vm_stat_tool(Shell& shell, const std::vector<std::string>& argv) {
    if (argv.size() != 1) {
        shell.output(2, "vm_stat: only single snapshots are supported\n");
        return 1;
    }
    const auto pages = darwin_vm_pages();
    const auto text = "Mach Virtual Memory Statistics: (page size of " + std::to_string(darwin_arm64_page_size) +
        " bytes)\nPages free: " + std::to_string(pages.free) + ".\nPages active: " + std::to_string(pages.active) +
        ".\nPages inactive: 0.\nPages wired down: 0.\n";
    return shell.output(1, text) ? 0 : 1;
}

// Literal stdin filters only. Reject regex syntax instead of silently
// interpreting it as fixed text and returning misleading matches.
int grep_stdin(Shell& shell, const std::vector<std::string>& argv) {
    const bool fixed = argv.size() == 3 && argv[1] == "-F";
    if (!fixed && (argv.size() != 2 || argv[1].starts_with('-') ||
                   argv[1].find_first_of(".*[^$\\") != std::string::npos)) {
        shell.output(2, "grep: supported syntax: grep [-F] literal (standard input only)\n");
        return 2;
    }
    std::string line;
    int status = 1;
    const auto flush = [&] {
        if (line.find(argv.back()) != line.npos) {
            if (!shell.output(1, line) || !shell.output(1, "\n")) return false;
            status = 0;
        }
        line.clear();
        return true;
    };
    const bool success = shell.standard_input([&](std::string_view chunk) {
        while (!chunk.empty()) {
            const auto end = chunk.find('\n');
            line += chunk.substr(0, end);
            if (end == chunk.npos) break;
            if (!flush()) return false;
            chunk.remove_prefix(end + 1);
        }
        return true;
    });
    if (!success || (!line.empty() && !flush())) return 2;
    return status;
}

} // namespace

std::optional<std::string> shell_syntax_error(std::string_view script) {
    try { static_cast<void>(parse(script)); return std::nullopt; }
    catch (const SyntaxError& error) { return error.message; }
}

int run_child_tool(const ChildLaunch& launch, const std::vector<std::string>& launch_options) {
    Shell shell(launch, launch_options);
    if (launch.tool == "echo") return shell.output(1, echo_output(launch.argv)) ? 0 : 1;
    if (launch.tool == "ls") return ls_tool(shell, launch.argv);
    if (launch.tool == "sleep") return sleep_tool(shell, launch.argv);
    if (launch.tool == "uname") return uname_tool(shell, launch.argv);
    if (launch.tool == "sw_vers") return sw_vers_tool(shell, launch.argv);
    if (launch.tool == "sysctl") return sysctl_tool(shell, launch.argv);
    if (launch.tool == "vm_stat") return vm_stat_tool(shell, launch.argv);
    if (launch.tool == "lsof") return lsof_cwd(shell, launch.argv);
    if (launch.tool == "grep") return grep_stdin(shell, launch.argv);
    if (launch.tool == "gencat") return gencat_tool(shell, launch.argv);
    if (launch.tool == "env") {
        std::string text;
        for (const auto& entry : launch.envp) text += entry + "\n";
        return shell.output(1, text) ? 0 : 1;
    }
    if (launch.tool == "socketfilterfw") {
        // The macOS application firewall does not exist under Alchemy:
        // incoming connections of guest programs are not filtered by it, so
        // adding, unblocking or removing an application is a successful no-op.
        const auto output = [&](int which, std::string_view text) { return shell.output(which, text) ? 0 : 1; };
        const auto& argv = launch.argv;
        if (argv.size() >= 2) {
            const auto& option = argv[1];
            if (option == "--getglobalstate") return output(1, "Firewall is disabled. (State = 0)\n");
            if (option == "--listapps") return output(1, "ALF: total number of apps = 0 \n");
            if ((option == "--add" || option == "--remove" || option == "--unblockapp" || option == "--blockapp") && argv.size() >= 3)
                return output(1, "Alchemy: no application firewall; nothing to change for " + argv[2] + "\n");
        }
        output(2, "socketfilterfw: unsupported option (Alchemy has no application firewall)\n");
        return 1;
    }
    if (launch.tool == "launchctl") {
        bool failed = false;
        const auto result = launchd::launchctl_main(launch, launch_options, [&](int fd, std::string_view text) {
            if (!shell.output(fd, text)) failed = true;
        });
        return failed && !result ? 1 : result;
    }
    if (launch.tool != "sh") throw std::runtime_error("unknown Alchemy child tool " + launch.tool);
    const auto& argv = launch.argv;
    std::size_t index = 1;
    std::optional<std::string> command;
    bool interactive = false;
    for (; index < argv.size(); ++index) {
        const auto& argument = argv[index];
        if (argument == "--") { ++index; break; }
        if (argument.size() < 2 || argument[0] != '-') break;
        for (std::size_t i = 1; i < argument.size(); ++i) {
            switch (argument[i]) {
            case 'c': command = std::string(); break;
            case 'e': shell.errexit = true; break;
            case 'u': case 'x': case 'f': case 'h': break;   // accepted, no effect in this subset
            case 'i': interactive = true; break;
            case 'l': break;
            default: shell.diagnose(std::string("unsupported option -") + argument[i]); return 2;
            }
        }
    }
    std::string script;
    if (command) {
        if (index >= argv.size()) { shell.diagnose("-c requires a command string"); return 2; }
        script = argv[index++];
        shell.positional.push_back(index < argv.size() ? argv[index++] : (argv.empty() ? std::string("sh") : argv[0]));
    } else if (index < argv.size()) {
        const auto file = argv[index++];
        std::ifstream input(shell.map(file), std::ios::binary);
        if (!input) { shell.diagnose(file + ": cannot open"); return 127; }
        std::ostringstream content; content << input.rdbuf();
        script = content.str();
        if (script.starts_with("#!")) { const auto end = script.find('\n'); script = end == std::string::npos ? std::string() : script.substr(end + 1); }
        shell.positional.push_back(file);
    } else {
        shell.positional.push_back(argv.empty() ? std::string("sh") : argv[0]);
        if (interactive || shell.terminal_input()) return shell.interactive();
        if (!shell.standard_input([&](std::string_view chunk) { script += chunk; return true; })) return 1;
    }
    for (; index < argv.size(); ++index) shell.positional.push_back(argv[index]);
    return shell.run_script(script);
}

} // namespace alchemy
