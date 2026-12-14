// Pseudo-terminals: posix_openpt (and /dev/ptmx), grantpt, unlockpt,
// ptsname, /dev/ttys<n>, openpty, ttyname, isatty, tcgetattr/tcsetattr,
// tcgetpgrp/tcsetpgrp and the terminal ioctls (attributes, window size,
// TIOCPTYGNAME, TIOCSCTTY, the foreground group).
//
// A terminal is a connected stream pair (connected_stream_pair): what the
// master writes the slave reads, and the other way. Both ends carry the
// Terminal, whose attributes are in a named section, so
// every process with an end (a child's inherited slave, a reopened
// /dev/ttys<n>) sees one termios and one window size. The master-side line
// discipline implements input mapping (ICRNL/INLCR/IGNCR), output mapping
// (OPOST|ONLCR), echo (ECHO/ECHOE/ECHOK/ECHOKE/ECHONL/ECHOCTL), canonical
// line editing (ICANON: VERASE/VKILL/VWERASE/VEOF/VEOL/VEOL2), signal
// generation (ISIG: VINTR/VQUIT/VSUSP), and TIOCSWINSZ SIGWINCH delivery.
// Raw-mode programs (shells, REPLs, curses) clear ICANON/ECHO/ISIG and bypass
// line editing cleanly.
//
// The host's own console (standard streams that are a console) has real
// termios too: tcgetattr/tcsetattr map ICANON, ECHO and ISIG onto its input
// modes (host::files::set_console_input_mode); see the comment at tcgetattr.
#include "alchemy/darwin/libsystem/services_impl.hpp"
#include "alchemy/darwin/libsystem/fs/shell_terminal.hpp"
#include "alchemy/process_tree.hpp"

#include <cstddef>

namespace alchemy {

static_assert(offsetof(TerminalShared, cc) == 32 && offsetof(TerminalShared, ispeed) == 56 &&
              offsetof(TerminalShared, rows) == 72, "TerminalShared starts with Darwin's struct termios and struct winsize");

namespace {
constexpr std::uint32_t enotty = 25, enxio = 6, enotsup = 45;
constexpr std::uint32_t terminal_limit = 512;   // ttys000-ttys511
constexpr std::size_t termios_size = 72, winsize_size = 8;

std::string section_name(std::uint32_t number) { return "alchemy-pty-v3-" + std::to_string(number); }

static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
constexpr std::uint64_t version_bits = 0xffffffff00000000ULL;

// Session leaders can exit without running any user-space destructors.
// Validate the published generation too, so PID reuse cannot inherit a tty.
std::uint64_t terminal_session(TerminalShared& shared) {
    auto owner = shared.session.load();
    while (owner) {
        const auto generation = process_tree::terminal_session_generation(static_cast<std::uint32_t>(owner));
        if (!generation || *generation == static_cast<std::uint32_t>(owner >> 32)) break;
        if (shared.session.compare_exchange_strong(owner, 0)) return 0;
    }
    return owner;
}

std::uint32_t foreground_group(TerminalShared& shared) {
    const auto owner = terminal_session(shared);
    const auto group = shared.foreground.load();
    return ((group ^ owner) & version_bits) ? 0 : static_cast<std::uint32_t>(group);
}

std::string device_name(std::uint32_t number) {
    auto digits = std::to_string(number);
    if (digits.size() < 3) digits.insert(0, 3 - digits.size(), '0');
    return "/dev/ttys" + digits;
}

// /dev/ttys<digits>: its number.
std::optional<std::uint32_t> device_number(std::string_view path) {
    constexpr std::string_view prefix = "/dev/ttys";
    if (!path.starts_with(prefix) || path.size() == prefix.size() || path.size() > prefix.size() + 6) return std::nullopt;
    std::uint32_t value = 0;
    for (const auto c : path.substr(prefix.size())) {
        if (c < '0' || c > '9') return std::nullopt;
        value = value * 10 + static_cast<std::uint32_t>(c - '0');
    }
    return value;
}

// A new terminal's attributes (<sys/ttydefaults.h>; a pty's cflag is CS8 | CREAD | HUPCL).
void initialize(TerminalShared& shared) {
    shared.iflag = 0x2b02;   // BRKINT | ICRNL | IXON | IXANY | IMAXBEL
    shared.oflag = 0x3;      // OPOST | ONLCR
    shared.cflag = 0x4b00;   // CREAD | CS8 | HUPCL
    shared.lflag = 0x5cb;    // ECHOKE | ECHOE | ECHO | ECHOCTL | ISIG | ICANON | IEXTEN
    constexpr std::uint8_t cc[20] = {4, 0xff, 0xff, 0x7f, 0x17, 0x15, 0x12, 0xff, 3, 0x1c, 0x1a, 0x19, 0x11, 0x13, 0x16, 0x0f, 1, 0, 0x14, 0xff};
    std::memcpy(shared.cc, cc, sizeof(cc));
    std::memset(shared.reserved, 0, sizeof(shared.reserved));
    shared.ispeed = shared.ospeed = 38400;
    shared.rows = shared.columns = shared.xpixel = shared.ypixel = 0;
    shared.session = 0;
    shared.foreground = 0;
    shared.unlocked = 0;
    shared.eof_pending.store(0, std::memory_order_relaxed);
    for (auto& event : shared.events) event.store(0, std::memory_order_relaxed);
}

// TIOCSWINSZ, openpty: the struct winsize at `address`. Returns true when any field changed.
bool set_window_size(const transmute::GuestMemory& memory, std::uint64_t address, TerminalShared& shared) {
    std::array<std::uint8_t, winsize_size> value{};
    memory.read_bytes(address, value);
    auto* dest = reinterpret_cast<std::uint8_t*>(&shared) + termios_size;
    const bool changed = std::memcmp(dest, value.data(), value.size()) != 0;
    std::memcpy(dest, value.data(), value.size());
    return changed;
}

// Darwin termios lflag bits (<sys/termios.h>).
constexpr std::uint64_t kEchoKe = 0x1, kEchoE = 0x2, kEchoK = 0x4, kEcho = 0x8, kEchoNl = 0x10,
                        kEchoCtl = 0x40, kIsig = 0x80, kIcanon = 0x100, kIexten = 0x400, kNoFlsh = 0x80000000ULL;
constexpr std::uint8_t kVDisable = 0xff;

bool is_ctrl_echo(std::uint8_t byte, std::uint64_t lflag) {
    return (lflag & kEchoCtl) != 0 && ((byte < 0x20 && byte != '\t' && byte != '\n' && byte != '\r') || byte == 0x7f);
}

void append_echo_raw(Terminal& term, std::uint8_t byte, const TerminalShared& shared) {
    if (byte == '\n' && (shared.oflag & 0x3) == 0x3) term.echo_buf.push_back('\r');
    term.echo_buf.push_back(byte);
}

void append_echo_char(Terminal& term, std::uint8_t byte, const TerminalShared& shared) {
    if (is_ctrl_echo(byte, shared.lflag)) {
        term.echo_buf.push_back('^');
        term.echo_buf.push_back(byte == 0x7f ? static_cast<std::uint8_t>('?') : static_cast<std::uint8_t>(byte + '@'));
    } else {
        append_echo_raw(term, byte, shared);
    }
}

void append_erase_visual(Terminal& term, std::uint8_t removed, const TerminalShared& shared) {
    const unsigned cols = is_ctrl_echo(removed, shared.lflag) ? 2U : 1U;
    for (unsigned i = 0; i < cols; ++i) {
        term.echo_buf.push_back('\b');
        term.echo_buf.push_back(' ');
        term.echo_buf.push_back('\b');
    }
}

// Slave-to-master output mapping (OPOST | ONLCR).
std::vector<std::uint8_t> map_slave_output(std::span<const std::uint8_t> input, const TerminalShared& shared) {
    std::vector<std::uint8_t> out;
    out.reserve(input.size() + input.size() / 8);
    const bool newline = (shared.oflag & 0x3) == 0x3;   // OPOST | ONLCR
    for (const auto byte : input) {
        if (byte == '\n' && newline) out.push_back('\r');
        out.push_back(byte);
    }
    return out;
}
} // namespace

Terminal::~Terminal() {
    if (section) {
        if (shared && shared != local.get()) static_cast<void>(host::sections::unmap(reinterpret_cast<std::uintptr_t>(shared)));
        host::close(section);
    }
}

std::shared_ptr<Terminal> DarwinServices::Impl::terminal_for(std::uint32_t number) {
    std::lock_guard lock(mutex);
    const auto found = terminals.find(number);
    return found == terminals.end() ? nullptr : found->second.lock();
}

std::shared_ptr<NetworkSocket> DarwinServices::Impl::terminal_socket(int descriptor) {
    const auto record = descriptor_file(descriptor);
    if (!record || !record->socket || !record->socket->terminal) return nullptr;
    if (record->closed) throw ServiceError{ebadf};
    return record->socket;
}

bool DarwinServices::Impl::is_terminal(int descriptor) {
    // The process's own standard streams (also when duplicated) are the
    // host's: a terminal when that is a console. Any other descriptor, also
    // one dup2'd or spawned onto 0-2 (a socket, a pipe), is itself.
    const auto standard = descriptor_file(descriptor);
    const auto which = !standard ? descriptor : standard->standard;
    if (which >= 0 && which < 3) {
        using host::process::Standard;
        const auto handle = host::process::standard_handle(which == 0 ? Standard::input : which == 1 ? Standard::output : Standard::error);
        return handle && host::files::is_console(handle);
    }
    const auto record = file(descriptor);
    std::lock_guard lock(record->mutex);
    if (record->closed) throw ServiceError{ebadf};
    if (record->socket) return record->socket->terminal != nullptr;
    if (record->directory || record->queue) return false;
    return record->native && host::files::is_character_device(record->native);
}

int DarwinServices::Impl::open_master_terminal(std::uint64_t flags) {
    if ((flags & 3) != 2) throw ServiceError{einval};   // O_RDWR
    auto terminal = std::make_shared<Terminal>();
    // The first number no process has a section for (the section ends with
    // the last process that has an end of the terminal).
    for (std::uint32_t number = 0; number < terminal_limit && !terminal->section; ++number) {
        const auto named = host::sections::open_named(section_name(number), sizeof(TerminalShared));
        if (!named) throw ServiceError{file_failure(named.error())};
        if (!named->created) { host::close(named->handle); continue; }
        terminal->number = number; terminal->section = named->handle;
    }
    if (!terminal->section) throw ServiceError{35};   // EAGAIN: every number is in use
    const auto view = host::sections::map(terminal->section, 0, sizeof(TerminalShared), true);
    if (!view) throw ServiceError{file_failure(view.error())};
    terminal->shared = reinterpret_cast<TerminalShared*>(*view);
    initialize(*terminal->shared);
    auto [master, slave] = connected_stream_pair();
    master->terminal = terminal; master->terminal_master = true;
    terminal->master_socket = master;
    if (flags & 4) master->status_flags |= 4U;   // O_NONBLOCK
    terminal->unopened = std::move(slave);
    auto record = std::make_shared<File>();
    record->socket = std::move(master);
    record->readable = record->writable = true;
    record->flags = 2;
    record->cloexec = (flags & 0x1000000) != 0;
    std::lock_guard lock(mutex);
    terminals[terminal->number] = terminal;
    return add_file_locked(record);
}

static std::shared_ptr<Terminal> open_terminal_section(std::uint32_t number) {
    auto terminal = std::make_shared<Terminal>();
    terminal->number = number;
    if (const auto section = host::sections::open_existing(section_name(number), true)) {
        terminal->section = *section;
        if (const auto view = host::sections::map(terminal->section, 0, sizeof(TerminalShared), true))
            terminal->shared = reinterpret_cast<TerminalShared*>(*view);
    }
    if (!terminal->shared) {
        // Every other end is gone: this process keeps the attributes alone.
        terminal->local = std::make_unique<TerminalShared>();
        initialize(*terminal->local);
        terminal->shared = terminal->local.get();
    }
    // Signals sent before this process acquired the terminal are not pending
    // in the new process. All of its descriptors share this observation.
    for (std::size_t i = 0; i < terminal->observed.size(); ++i)
        terminal->observed[i].store(terminal->shared->events[i].load());
    return terminal;
}

ShellTerminal::ShellTerminal(std::uint32_t number) : terminal(open_terminal_section(number)) {}
ShellTerminal::~ShellTerminal() { end_edit(); }
bool ShellTerminal::map_newlines() const { return (terminal->shared->oflag & 3) == 3; }
void ShellTerminal::begin_edit() {
    if (editing) return;
    saved_flags = terminal->shared->lflag;
    terminal->shared->lflag &= ~(kEcho | kIcanon | kIsig | kEchoNl);
    editing = true;
}
void ShellTerminal::end_edit() {
    if (!editing) return;
    terminal->shared->lflag = saved_flags;
    editing = false;
}

void DarwinServices::Impl::attach_terminal(const std::shared_ptr<NetworkSocket>& socket, std::uint32_t number, bool master) {
    auto terminal = terminal_for(number);
    if (!terminal) {
        terminal = open_terminal_section(number);
        std::lock_guard lock(mutex);
        terminals[number] = terminal;
    }
    socket->terminal = std::move(terminal);
    socket->terminal_master = master;
    if (master) socket->terminal->master_socket = socket;
}

std::optional<int> DarwinServices::Impl::open_pseudo_terminal(const std::filesystem::path& name, std::uint64_t flags) {
    if (!name.has_root_directory() || name.has_root_name()) return std::nullopt;
    const auto text = name.generic_u8string();
    const std::string_view path(reinterpret_cast<const char*>(text.data()), text.size());
    if (path == "/dev/ptmx") return open_master_terminal(flags);
    const auto number = device_number(path);
    const bool controlling = path == "/dev/tty";
    if (!number && !controlling) return std::nullopt;
    if (flags & 0x100000) throw ServiceError{enotdir};   // O_DIRECTORY
    if ((flags & 3) == 3) throw ServiceError{einval};
    // A slave end this process already has (one it inherited), else the
    // master's slave end on its first open here.
    std::shared_ptr<NetworkSocket> slave;
    const auto consider = [&](const std::shared_ptr<File>& record) {
        if (slave || !record || record->closed || !record->socket || record->socket->closed) return;
        const auto& socket = record->socket;
        if (!socket->terminal || socket->terminal_master) return;
        if (controlling ? static_cast<std::uint32_t>(terminal_session(*socket->terminal->shared)) == terminal_sid()
                        : socket->terminal->number == *number) slave = socket;
    };
    auto record = std::make_shared<File>();
    record->readable = (flags & 3) != 1; record->writable = (flags & 3) != 0;
    record->flags = flags & 3; record->cloexec = (flags & 0x1000000) != 0;
    record->stream_status = std::make_shared<std::atomic<std::uint32_t>>(static_cast<std::uint32_t>(flags & 4));
    int fd;
    {
        std::lock_guard lock(mutex);
        if (overlay) for (const auto& [descriptor, slot] : overlay->slots) consider(slot.file);
        else for (const auto& [descriptor, entry] : files) consider(entry);
        std::shared_ptr<Terminal> first;
        if (!slave) {
            if (controlling) throw ServiceError{enxio};
            const auto found = terminals.find(*number);
            if (found != terminals.end()) first = found->second.lock();
            if (!first || !first->unopened) throw ServiceError{enxio};
        }
        // Publish under the same lock as the lookup. An EMFILE or allocation
        // failure must leave the master's unopened peer available for retry.
        fd = add_file_locked(record);
        if (first) {
            slave = std::move(first->unopened);
            slave->terminal = std::move(first);
        } else ++slave->aliases;
        record->socket = slave;
    }
    if (!controlling && !overlay && !(flags & 0x20000) && own_sid == own_pid) {
        // A terminal already owned by another session may still be opened.
        try { claim_terminal(slave); } catch (const ServiceError&) {}
    }
    return fd;
}

void DarwinServices::Impl::set_foreground(TerminalShared& shared, std::uint32_t group) {
    if (!group || group > INT32_MAX) throw ServiceError{einval};
    // A worker's prospective session/group is private until exec. Never
    // publish one of its temporary IDs in the parent's shared terminal.
    if (fork_child) throw ServiceError{enotsup};
    auto current = shared.foreground.load();
    for (;;) {
        const auto owner = terminal_session(shared);
        if (owner && static_cast<std::uint32_t>(owner) != own_sid) throw ServiceError{enotty};
        if (!terminal_group_in_session(group)) throw ServiceError{eperm};
        if (shared.foreground.compare_exchange_strong(current, (owner & version_bits) | group)) return;
    }
}

void DarwinServices::Impl::deliver_terminal_signal(Terminal& terminal, std::uint64_t signal) {
    const auto group = foreground_group(*terminal.shared);
    if (!group) return;
    for (std::size_t i = 0; i < TerminalShared::signals.size(); ++i) {
        if (TerminalShared::signals[i] != signal) continue;
        auto& event = terminal.shared->events[i];
        auto old = event.load();
        const auto target = static_cast<std::uint64_t>(group) << 32;
        while (!event.compare_exchange_weak(old, target | static_cast<std::uint32_t>(old + 1))) {}
        // The receiving process owns the disposition and mask, including
        // when the sender is its parent and also owns the master descriptor.
        check_terminal_signals(terminal);
        return;
    }
}

void DarwinServices::Impl::check_terminal_signals(Terminal& terminal) {
    if (!deliver_self_signal || fork_child) return;
    for (std::size_t i = 0; i < terminal.observed.size(); ++i) {
        auto seen = terminal.observed[i].load();
        const auto event = terminal.shared->events[i].load();
        if (seen == event || !terminal.observed[i].compare_exchange_strong(seen, event)) continue;
        if ((event >> 32) != own_pgid) continue;
        const auto sid = static_cast<std::uint32_t>(terminal.shared->session.load());
        if (!sid || sid == own_sid) deliver_self_signal(TerminalShared::signals[i]);
    }
}

std::uint64_t DarwinServices::Impl::terminal_read(transmute::GuestMemory& memory, const std::shared_ptr<File>& record,
    std::uint64_t address, std::uint64_t size) {
    const auto& socket = *record->socket;
    auto& terminal = *socket.terminal;
    if (!size) return 0;
    if (socket.terminal_master) {
        std::vector<std::uint8_t> echoed;
        {
            std::lock_guard lock(terminal.gate);
            if (!terminal.echo_buf.empty()) {
                const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(size, terminal.echo_buf.size()));
                echoed.assign(terminal.echo_buf.begin(), terminal.echo_buf.begin() + static_cast<std::ptrdiff_t>(take));
                terminal.echo_buf.erase(terminal.echo_buf.begin(), terminal.echo_buf.begin() + static_cast<std::ptrdiff_t>(take));
            }
        }
        if (!echoed.empty()) {
            validate(memory, address, echoed.size(), true);
            memory.write_bytes(address, echoed);
            return echoed.size();
        }
        return network_io(memory, record, address, size, 0, false);
    }
    // Slave side: deliver cross-process terminal signals and honor queued VEOF pulses.
    check_terminal_signals(terminal);
    if (terminal.shared->eof_pending.load(std::memory_order_acquire) > 0) {
        bool has_socket_bytes = false;
        {
            std::lock_guard slock(record->socket->gate);
            if (!record->closed && !record->socket->closed) {
                if (const auto avail = host::net::readable_bytes(record->socket->handle); avail && *avail > 0)
                    has_socket_bytes = true;
            }
        }
        if (!has_socket_bytes) {
            std::uint32_t expected = terminal.shared->eof_pending.load(std::memory_order_acquire);
            while (expected > 0 && !terminal.shared->eof_pending.compare_exchange_weak(expected, expected - 1, std::memory_order_acq_rel)) {}
            if (expected > 0) return 0;
        }
    }
    const auto received = network_io(memory, record, address, size, 0, false);
    check_terminal_signals(terminal);
    // Transport EOF means the final master has hung up. A canonical VEOF
    // above is just a line-discipline event and leaves the session intact.
    if (!received) terminal.shared->session.store(0);
    return received;
}

std::uint64_t DarwinServices::Impl::terminal_write(transmute::GuestMemory& memory, const std::shared_ptr<File>& record,
    std::uint64_t address, std::uint64_t size) {
    const auto& socket = *record->socket;
    auto& terminal = *socket.terminal;
    auto& shared = *terminal.shared;
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(size, 65536));   // a short write, as a terminal's
    validate(memory, address, count, false);
    std::vector<std::uint8_t> input(count);
    memory.read_bytes(address, input);

    if (!socket.terminal_master) {
        check_terminal_signals(terminal);
        const auto output = map_slave_output(input, shared);
        if (output == input) return network_io(memory, record, address, count, 0, true);
        const auto temporary = context.allocate_guest(std::max<std::size_t>(output.size(), 1));
        std::uint64_t sent;
        try {
            memory.write_bytes(temporary, output);
            sent = network_io(memory, record, temporary, output.size(), 0, true);
        } catch (...) { context.release_guest(temporary); throw; }
        context.release_guest(temporary);
        if (sent == output.size()) return count;
        std::uint64_t consumed = 0, covered = 0;
        for (const auto byte : input) {
            const auto width = map_slave_output(std::span(&byte, 1), shared).size();
            if (covered + width > sent) break;
            covered += width; ++consumed;
        }
        return std::max<std::uint64_t>(consumed, sent ? 1 : 0);
    }

    // Master-side synchronous line discipline: input flags, ISIG, ICANON editing, and ECHO.
    std::vector<std::uint8_t> to_slave;
    std::vector<std::uint64_t> signals;
    to_slave.reserve(count);
    {
        std::lock_guard lock(terminal.gate);
        const auto iflag = shared.iflag;
        const auto lflag = shared.lflag;
        const auto matches_cc = [&](std::size_t idx, std::uint8_t b) {
            return shared.cc[idx] != kVDisable && b == shared.cc[idx];
        };
        for (auto byte : input) {
            if (byte == '\r') {
                if (iflag & 0x80) continue;        // IGNCR
                if (iflag & 0x100) byte = '\n';    // ICRNL
            } else if (byte == '\n' && (iflag & 0x40)) {
                byte = '\r';                       // INLCR
            }
            if (lflag & kIsig) {
                std::uint64_t sig = 0;
                if (matches_cc(8, byte)) sig = 2;       // VINTR -> SIGINT
                else if (matches_cc(9, byte)) sig = 3;  // VQUIT -> SIGQUIT
                else if (matches_cc(10, byte)) sig = 18; // VSUSP -> SIGTSTP
                if (sig) {
                    if (lflag & kEcho) append_echo_char(terminal, byte, shared);
                    if (!(lflag & kNoFlsh)) terminal.line_buf.clear();
                    signals.push_back(sig);
                    continue;
                }
            }
            if (!(lflag & kIcanon)) {
                if (!terminal.line_buf.empty()) {
                    to_slave.insert(to_slave.end(), terminal.line_buf.begin(), terminal.line_buf.end());
                    terminal.line_buf.clear();
                }
                if (lflag & kEcho) append_echo_char(terminal, byte, shared);
                to_slave.push_back(byte);
                continue;
            }
            // Canonical mode (ICANON): VERASE, VWERASE, VKILL, VEOF, VEOL/VEOL2/'\n'.
            if (matches_cc(3, byte)) {   // VERASE
                if (!terminal.line_buf.empty()) {
                    const auto removed = terminal.line_buf.back();
                    terminal.line_buf.pop_back();
                    if (lflag & kEcho) {
                        if (lflag & kEchoE) append_erase_visual(terminal, removed, shared);
                        else append_echo_char(terminal, byte, shared);
                    }
                }
                continue;
            }
            if ((lflag & kIexten) && matches_cc(4, byte)) {   // VWERASE
                while (!terminal.line_buf.empty() && (terminal.line_buf.back() == ' ' || terminal.line_buf.back() == '\t')) {
                    const auto removed = terminal.line_buf.back();
                    terminal.line_buf.pop_back();
                    if ((lflag & kEcho) && (lflag & kEchoE)) append_erase_visual(terminal, removed, shared);
                }
                while (!terminal.line_buf.empty() && terminal.line_buf.back() != ' ' && terminal.line_buf.back() != '\t') {
                    const auto removed = terminal.line_buf.back();
                    terminal.line_buf.pop_back();
                    if ((lflag & kEcho) && (lflag & kEchoE)) append_erase_visual(terminal, removed, shared);
                }
                continue;
            }
            if (matches_cc(5, byte)) {   // VKILL
                if (lflag & kEcho) {
                    if ((lflag & kEchoKe) && (lflag & kEchoE)) {
                        while (!terminal.line_buf.empty()) {
                            append_erase_visual(terminal, terminal.line_buf.back(), shared);
                            terminal.line_buf.pop_back();
                        }
                    } else {
                        append_echo_char(terminal, byte, shared);
                        if (lflag & kEchoK) append_echo_raw(terminal, '\n', shared);
                    }
                }
                terminal.line_buf.clear();
                continue;
            }
            if (matches_cc(0, byte)) {   // VEOF
                if (!terminal.line_buf.empty()) {
                    to_slave.insert(to_slave.end(), terminal.line_buf.begin(), terminal.line_buf.end());
                    terminal.line_buf.clear();
                } else {
                    shared.eof_pending.fetch_add(1, std::memory_order_acq_rel);
                }
                continue;
            }
            const bool is_eol = byte == '\n' || matches_cc(1, byte) || matches_cc(2, byte);
            terminal.line_buf.push_back(byte);
            if ((lflag & kEcho) || (byte == '\n' && (lflag & kEchoNl))) {
                append_echo_char(terminal, byte, shared);
            }
            if (is_eol) {
                to_slave.insert(to_slave.end(), terminal.line_buf.begin(), terminal.line_buf.end());
                terminal.line_buf.clear();
            }
        }
    }

    // Publish control characters before a following byte wakes a slave.
    for (const auto sig : signals) deliver_terminal_signal(terminal, sig);
    if (!to_slave.empty()) {
        const auto temporary = context.allocate_guest(to_slave.size());
        try {
            memory.write_bytes(temporary, to_slave);
            static_cast<void>(network_io(memory, record, temporary, to_slave.size(), 0, true));
        } catch (...) { context.release_guest(temporary); throw; }
        context.release_guest(temporary);
    }
    return count;
}

std::uint64_t DarwinServices::Impl::terminal_stat(transmute::GuestMemory& memory, std::uint64_t result, const NetworkSocket& socket) {
    // A character device, ttys major 16 (the master: ptc, major 15).
    const auto number = socket.terminal->number;
    const DeviceNode node{"", 020620, false, ((socket.terminal_master ? 15U : 16U) << 24) | number,
                          (socket.terminal_master ? 0x50544300U : 0x54545900U) | number};
    return device_stat(memory, result, node, 0);
}

// Darwin's tcgetsid uses TIOCGSID. It reports the terminal's session
// leader, independently of the caller's session and the foreground group.
static std::uint32_t terminal_session_id(TerminalShared& shared) {
    const auto sid = static_cast<std::uint32_t>(terminal_session(shared));
    if (!sid) throw ServiceError{enotty};
    return sid;
}

std::optional<std::uint64_t> DarwinServices::Impl::terminal_ioctl(transmute::GuestMemory& memory, const std::shared_ptr<File>& record,
    std::uint64_t request, std::uint64_t stack) {
    const auto& socket = *record->socket;
    auto& shared = *socket.terminal->shared;
    const auto argument = [&](std::uint64_t size, bool out) { const auto value = memory.read64(stack); validate(memory, value, size, out); return value; };
    auto* bytes = reinterpret_cast<std::uint8_t*>(&shared);
    switch (request) {
    case 0x40487413: {   // TIOCGETA (tcgetattr)
        const auto at = argument(termios_size, true);
        memory.write_bytes(at, std::span<const std::uint8_t>(bytes, termios_size));
        return 0;
    }
    case 0x80487414: case 0x80487415: case 0x80487416: {   // TIOCSETA, TIOCSETAW, TIOCSETAF (tcsetattr)
        const auto at = argument(termios_size, false);
        std::array<std::uint8_t, termios_size> value{};
        memory.read_bytes(at, value);
        const bool flush = request == 0x80487416;
        std::vector<std::uint8_t> to_flush;
        std::shared_ptr<NetworkSocket> master_sock;
        {
            std::lock_guard lock(socket.terminal->gate);
            const auto old_lflag = shared.lflag;
            std::memcpy(bytes, value.data(), value.size());
            if (flush) {
                socket.terminal->line_buf.clear();
                socket.terminal->echo_buf.clear();
                shared.eof_pending.store(0, std::memory_order_release);
            } else if ((old_lflag & kIcanon) && !(shared.lflag & kIcanon) && !socket.terminal->line_buf.empty()) {
                to_flush.swap(socket.terminal->line_buf);
                master_sock = socket.terminal->master_socket.lock();
            }
        }
        if (!to_flush.empty() && master_sock) {
            std::lock_guard slock(master_sock->gate);
            if (!master_sock->closed && master_sock->handle) {
                static_cast<void>(host::net::send(master_sock->handle, std::as_bytes(std::span(to_flush)), 0));
            }
        }
        return 0;
    }
    case 0x40087468: {   // TIOCGWINSZ
        memory.write_bytes(argument(winsize_size, true), std::span<const std::uint8_t>(bytes + termios_size, winsize_size));
        return 0;
    }
    case 0x80087467: {   // TIOCSWINSZ
        if (set_window_size(memory, argument(winsize_size, false), shared)) {
            deliver_terminal_signal(*socket.terminal, 28);   // SIGWINCH
        }
        return 0;
    }
    case 0x40807453: {   // TIOCPTYGNAME: the master's slave name (libuv tells the ends apart by it)
        if (!socket.terminal_master) return std::nullopt;
        put_text(memory, argument(128, true), device_name(socket.terminal->number));
        return 0;
    }
    case 0x20007454: case 0x20007452:   // TIOCPTYGRANT, TIOCPTYUNLK
        if (!socket.terminal_master) return std::nullopt;
        if (request == 0x20007452) shared.unlocked = 1;
        return 0;
    case 0x20007461:   // TIOCSCTTY
        claim_terminal(record->socket);
        return 0;
    case 0x40047463: {   // TIOCGSID
        const auto output = argument(4, true);
        memory.write32(output, terminal_session_id(shared));
        return 0;
    }
    case 0x40047477: {   // TIOCGPGRP
        const auto group = foreground_group(shared);
        // Darwin's controller ioctl returns zero when there is no group.
        // Only the slave requires an attached controlling terminal.
        if (!group && !socket.terminal_master) throw ServiceError{enotty};
        memory.write32(argument(4, true), group);
        return 0;
    }
    case 0x80047476:   // TIOCSPGRP
        set_foreground(shared, memory.read32(argument(4, false)));
        return 0;
    case 0x40047473:   // TIOCOUTQ: written bytes are already sent
        memory.write32(argument(4, true), 0);
        return 0;
    case 0x80047410: {   // TIOCFLUSH
        std::lock_guard lock(socket.terminal->gate);
        socket.terminal->line_buf.clear();
        socket.terminal->echo_buf.clear();
        shared.eof_pending.store(0, std::memory_order_release);
        return 0;
    }
    case 0x2000740d: case 0x2000740e: case 0x20007471:   // TIOCEXCL, TIOCNXCL, TIOCNOTTY
        return 0;
    default:
        return std::nullopt;
    }
}

void DarwinServices::Impl::claim_terminal(const std::shared_ptr<NetworkSocket>& socket) {
    if (!socket || !socket->terminal) throw ServiceError{enotty};
    if (socket->terminal_master) throw ServiceError{einval};
    if (overlay || own_sid != own_pid) throw ServiceError{eperm};
    const auto generation = process_tree::terminal_session_generation(own_pid).value_or(0);
    if (!generation) throw ServiceError{eio};
    const auto owner = (static_cast<std::uint64_t>(generation) << 32) | own_pid;
    std::lock_guard lock(mutex);
    auto& shared = *socket->terminal->shared;
    auto previous = terminal_session(shared);
    if (previous == owner) return;
    if (previous) throw ServiceError{eperm};
    for (const auto& entry : terminals) {
        const auto other = entry.second.lock();
        if (other && other != socket->terminal && other->shared->session.load() == owner) throw ServiceError{eperm};
    }
    if (!shared.session.compare_exchange_strong(previous, owner)) throw ServiceError{eperm};
    shared.foreground.store((owner & version_bits) | own_pgid);
}

void DarwinServices::Impl::login_tty(int descriptor) {
    const auto socket = terminal_socket(descriptor);
    if (!socket) throw ServiceError{enotty};
    if (socket->terminal_master) throw ServiceError{einval};
    if (overlay) throw ServiceError{eperm};
    if (nofile_limit() < 3) throw ServiceError{ebadf};
    if (own_sid != own_pid) {
        if (own_pgid == own_pid) throw ServiceError{eperm};
        own_sid = own_pgid = own_pid;
        publish_identity();
    }
    claim_terminal(socket);
    for (int target = 0; target < 3; ++target)
        if (target != descriptor) static_cast<void>(duplicate(descriptor, 0, target));
    if (descriptor > 2) static_cast<void>(close(descriptor));
}

DarwinServices::Impl::PtyPair DarwinServices::Impl::open_pty(transmute::GuestMemory& memory,
        std::uint64_t name_address, std::uint64_t termios, std::uint64_t winsize) {
    PtyPair pair;
    pair.master = open_master_terminal(2);
    try {
        const auto socket = terminal_socket(pair.master);
        if (!socket || !socket->terminal_master) throw ServiceError{ebadf};
        pair.terminal = socket->terminal;
        const auto name = device_name(pair.terminal->number);
        auto& shared = *pair.terminal->shared;
        if (termios) {
            validate(memory, termios, termios_size, false);
            std::array<std::uint8_t, termios_size> value{};
            memory.read_bytes(termios, value);
            std::memcpy(&shared, value.data(), value.size());
        }
        if (winsize) { validate(memory, winsize, winsize_size, false); set_window_size(memory, winsize, shared); }
        if (name_address) validate(memory, name_address, name.size() + 1, true);
        const auto slave = open_pseudo_terminal(std::filesystem::path(name), 2 | 0x20000); // O_RDWR | O_NOCTTY
        if (!slave) throw ServiceError{enoent};
        pair.slave = *slave;
        if (name_address) put_text(memory, name_address, name);
        return pair;
    } catch (...) {
        close_pty(pair);
        throw;
    }
}

void DarwinServices::Impl::close_pty(const PtyPair& pair, bool keep_master) noexcept {
    // Atfork callbacks may have closed a descriptor and reused its number.
    for (const auto fd : {pair.slave, pair.master}) {
        if (fd < 0 || (keep_master && fd == pair.master)) continue;
        try {
            const auto socket = terminal_socket(fd);
            if (socket && socket->terminal == pair.terminal && socket->terminal_master == (fd == pair.master))
                static_cast<void>(close(fd));
        } catch (...) {}
    }
}

void DarwinServices::Impl::check_fork_pty(const PtyPair& pair) {
    const auto master = terminal_socket(pair.master);
    const auto slave = terminal_socket(pair.slave);
    if (!pair.terminal || pair.terminal->number >= terminal_limit || pair.terminal->local ||
        !master || !slave || !master->terminal_master || slave->terminal_master ||
        master->terminal != pair.terminal || slave->terminal != pair.terminal || nofile_limit() < 3)
        throw ServiceError{ebadf};
}

void DarwinServices::Impl::install_terminals() {
    const auto master = [this](std::uint64_t descriptor) {
        if (descriptor > INT32_MAX) throw ServiceError{ebadf};
        const auto socket = terminal_socket(static_cast<int>(descriptor));
        if (!socket || !socket->terminal_master) throw ServiceError{einval};
        return socket;
    };
    const auto name_buffer = [this] {
        std::lock_guard lock(mutex);
        if (!terminal_name) terminal_name = context.allocate_guest(128);
        return terminal_name;
    };
    install("_posix_openpt", [this](auto& s, auto&) { return static_cast<std::uint64_t>(open_master_terminal(s.x[0])); });
    install("_grantpt", [master](auto& s, auto&) { static_cast<void>(master(s.x[0])); return std::uint64_t{0}; });
    install("_unlockpt", [master](auto& s, auto&) { master(s.x[0])->terminal->shared->unlocked = 1; return std::uint64_t{0}; });
    install("_ptsname", [master, name_buffer](auto& s, auto& m) {
        const auto name = device_name(master(s.x[0])->terminal->number);
        const auto buffer = name_buffer();
        put_text(m, buffer, name);
        return buffer;
    }, 0);
    install("_ptsname_r", [master](auto& s, auto& m) {
        const auto name = device_name(master(s.x[0])->terminal->number);
        if (!s.x[1]) throw ServiceError{einval};
        if (s.x[2] < name.size() + 1) throw ServiceError{erange};
        validate(m, s.x[1], name.size() + 1, true);
        put_text(m, s.x[1], name);
        return std::uint64_t{0};
    });
    // openpty(amaster, aslave, name, termp, winp).
    install("_openpty", [this](auto& s, auto& m) {
        validate(m, s.x[0], 4, true); validate(m, s.x[1], 4, true);
        const auto pair = open_pty(m, s.x[2], s.x[3], s.x[4]);
        try {
            m.write32(s.x[0], static_cast<std::uint32_t>(pair.master));
            m.write32(s.x[1], static_cast<std::uint32_t>(pair.slave));
        } catch (...) {
            close_pty(pair);
            throw;
        }
        return std::uint64_t{0};
    });
    install("_login_tty", [this](auto& s, auto&) {
        if (s.x[0] > INT32_MAX) throw ServiceError{ebadf};
        login_tty(static_cast<int>(s.x[0]));
        return std::uint64_t{0};
    });
    // ttyname: a pseudo-terminal end is /dev/ttys<n>; the console is /dev/tty.
    install("_ttyname", [this, name_buffer](auto& s, auto& m) {
        if (s.x[0] > INT32_MAX) throw ServiceError{ebadf};
        const auto descriptor = static_cast<int>(s.x[0]);
        const auto socket = terminal_socket(descriptor);
        if (!socket && !is_terminal(descriptor)) throw ServiceError{enotty};
        const auto buffer = name_buffer();
        put_text(m, buffer, socket ? device_name(socket->terminal->number) : std::string("/dev/tty"));
        return buffer;
    }, 0);
    // ttyname_r returns the error number.
    install("_ttyname_r", [this](auto& s, auto& m) -> std::uint64_t {
        try {
            if (s.x[0] > INT32_MAX) return ebadf;
            const auto descriptor = static_cast<int>(s.x[0]);
            const auto socket = terminal_socket(descriptor);
            if (!socket && !is_terminal(descriptor)) return enotty;
            const auto name = socket ? device_name(socket->terminal->number) : std::string("/dev/tty");
            if (s.x[2] < name.size() + 1) return erange;
            validate(m, s.x[1], name.size() + 1, true);
            put_text(m, s.x[1], name);
            return 0;
        } catch (const ServiceError& error) { return error.value; }
    });
    // A console (the host's terminal) behind termios: ICANON is its line input, ECHO its echo (the
    // console echoes only in line mode, so without ICANON nothing is echoed), ISIG Ctrl+C as an
    // interrupt; without ICANON, special keys arrive as escape sequences, as from a terminal, and
    // escape sequences written to it are interpreted. Other fields read back as last set (the
    // defaults of a new terminal at first). TCSAFLUSH discards typed input.
    constexpr std::uint64_t lflag_echo = 0x8 | 0x2 | 0x1 | 0x40;   // ECHO | ECHOE | ECHOKE | ECHOCTL
    constexpr std::uint64_t lflag_isig = 0x80, lflag_icanon = 0x100;
    const auto console_input = []() -> host::Handle {
        using host::process::Standard;
        const auto input = host::process::standard_handle(Standard::input);
        if (!input || !host::files::is_console(input)) throw ServiceError{enotty};
        return input;
    };
    const auto console_get = [this, console_input, lflag_echo, lflag_isig, lflag_icanon](transmute::GuestMemory& m, std::uint64_t address) {
        TerminalShared value{};
        initialize(value);
        { std::lock_guard lock(mutex); if (console_attributes) std::memcpy(&value, console_attributes->data(), termios_size); }
        const auto mode = host::files::console_input_mode(console_input());
        if (!mode) throw ServiceError{file_failure(mode.error())};
        value.lflag &= ~(lflag_echo | lflag_isig | lflag_icanon);
        if (mode->line) value.lflag |= lflag_icanon;
        if (mode->line && mode->echo) value.lflag |= lflag_echo;
        if (mode->signals) value.lflag |= lflag_isig;
        validate(m, address, termios_size, true);
        m.write_bytes(address, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&value), termios_size));
    };
    const auto console_set = [this, console_input, lflag_isig, lflag_icanon](transmute::GuestMemory& m, std::uint64_t action, std::uint64_t address) {
        validate(m, address, termios_size, false);
        std::array<std::uint8_t, termios_size> bytes{};
        m.read_bytes(address, bytes);
        TerminalShared value{};
        std::memcpy(&value, bytes.data(), termios_size);
        const auto input = console_input();
        const host::files::ConsoleInputMode mode{(value.lflag & lflag_icanon) != 0, (value.lflag & 0x8) != 0, (value.lflag & lflag_isig) != 0,
                                                 (value.lflag & lflag_icanon) == 0};
        if (const auto set = host::files::set_console_input_mode(input, mode); !set) throw ServiceError{file_failure(set.error())};
        using host::process::Standard;
        if (const auto output = host::process::standard_handle(Standard::output); output && host::files::is_console(output))
            static_cast<void>(host::files::enable_console_escape_sequences(output));
        if ((action & ~0x10ULL) == 2) static_cast<void>(host::files::flush_console_input(input));   // TCSAFLUSH
        std::lock_guard lock(mutex);
        console_attributes = bytes;
    };
    // ---- termios ----
    // struct termios { tcflag_t c_iflag, c_oflag, c_cflag, c_lflag (8 bytes each); cc_t c_cc[20]; speed_t c_ispeed, c_ospeed; }
    for (const bool input : {true, false}) {
        const auto offset = input ? offsetof(TerminalShared, ispeed) : offsetof(TerminalShared, ospeed);
        install(input ? "_cfgetispeed" : "_cfgetospeed", [offset](auto& s, auto& m) {
            validate(m, s.x[0], termios_size, false);
            return m.read64(s.x[0] + offset);
        });
        install(input ? "_cfsetispeed" : "_cfsetospeed", [offset](auto& s, auto& m) {
            validate(m, s.x[0], termios_size, true);
            m.write64(s.x[0] + offset, s.x[1]);
            return std::uint64_t{0};
        });
    }
    install("_cfmakeraw", [](auto& s, auto& m) {
        const auto t = s.x[0];
        validate(m, t, termios_size, true);
        auto iflag = m.read64(t), oflag = m.read64(t + 8), cflag = m.read64(t + 16), lflag = m.read64(t + 24);
        iflag &= ~std::uint64_t{0x2000 | 0x400 | 0x10 | 0x2 | 0x8 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200 | 0x4};   // IMAXBEL IXOFF INPCK BRKINT PARMRK ISTRIP INLCR IGNCR ICRNL IXON IGNPAR
        iflag |= 0x1;   // IGNBRK
        oflag &= ~std::uint64_t{0x1};   // OPOST
        lflag &= ~std::uint64_t{0x8 | 0x2 | 0x4 | 0x10 | 0x100 | 0x80 | 0x400 | 0x80000000ULL | 0x400000 | 0x20000000};   // ECHO ECHOE ECHOK ECHONL ICANON ISIG IEXTEN NOFLSH TOSTOP PENDIN
        cflag &= ~std::uint64_t{0x300 | 0x1000};   // CSIZE PARENB
        cflag |= 0x300 | 0x800;   // CS8 CREAD
        m.write64(t, iflag);
        m.write64(t + 8, oflag);
        m.write64(t + 16, cflag);
        m.write64(t + 24, lflag);
        m.write8(t + 32 + 16, 1);   // c_cc[VMIN]
        m.write8(t + 32 + 17, 0);   // c_cc[VTIME]
        return std::uint64_t{0};
    });
    install("_cfsetspeed", [](auto& s, auto& m) {
        validate(m, s.x[0], termios_size, true);
        m.write64(s.x[0] + 56, s.x[1]);
        m.write64(s.x[0] + 64, s.x[1]);
        return std::uint64_t{0};
    });
    const auto require_tty = [this](std::uint64_t fd) {
        if (fd > INT32_MAX) throw ServiceError{ebadf};
        // is_terminal propagates EBADF for closed descriptors.
        if (!is_terminal(static_cast<int>(fd))) throw ServiceError{enotty};
    };
    // Output is passed on synchronously. Discarding all queued input,
    // serial flow control and transmitting a break are unsupported.
    install("_tcdrain", [require_tty](auto& s, auto&) {
        require_tty(s.x[0]);
        return std::uint64_t{0};
    });
    install("_tcflush", [require_tty](auto& s, auto&) {
        const auto queue = static_cast<std::uint32_t>(s.x[1]);
        if (queue < 1 || queue > 3) throw ServiceError{einval};
        require_tty(s.x[0]);
        if (queue != 2) throw ServiceError{enotsup}; // TCOFLUSH
        return std::uint64_t{0};
    });
    install("_tcflow", [require_tty](auto& s, auto&) -> std::uint64_t {
        const auto action = static_cast<std::uint32_t>(s.x[1]);
        if (action < 1 || action > 4) throw ServiceError{einval};
        require_tty(s.x[0]);
        throw ServiceError{enotsup};
    });
    install("_tcsendbreak", [require_tty](auto& s, auto&) -> std::uint64_t {
        require_tty(s.x[0]);
        throw ServiceError{enotsup};
    });
    install("_tcgetattr", [this, console_get](auto& s, auto& m) {
        if (s.x[0] > INT32_MAX) throw ServiceError{ebadf};
        const auto socket = terminal_socket(static_cast<int>(s.x[0]));
        if (!socket) {
            if (!is_terminal(static_cast<int>(s.x[0]))) throw ServiceError{enotty};
            console_get(m, s.x[1]);
            return std::uint64_t{0};
        }
        validate(m, s.x[1], termios_size, true);
        m.write_bytes(s.x[1], std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(socket->terminal->shared), termios_size));
        return std::uint64_t{0};
    });
    install("_tcsetattr", [this, console_set](auto& s, auto& m) {
        if (s.x[0] > INT32_MAX) throw ServiceError{ebadf};
        if ((s.x[1] & ~0x10ULL) > 2) throw ServiceError{einval};   // TCSANOW, TCSADRAIN, TCSAFLUSH (| TCSASOFT)
        const auto socket = terminal_socket(static_cast<int>(s.x[0]));
        if (!socket) {
            if (!is_terminal(static_cast<int>(s.x[0]))) throw ServiceError{enotty};
            console_set(m, s.x[1], s.x[2]);
            return std::uint64_t{0};
        }
        validate(m, s.x[2], termios_size, false);
        std::array<std::uint8_t, termios_size> value{};
        m.read_bytes(s.x[2], value);
        const bool flush = (s.x[1] & ~0x10ULL) == 2;   // TCSAFLUSH
        std::vector<std::uint8_t> to_flush;
        std::shared_ptr<NetworkSocket> master_sock;
        {
            std::lock_guard lock(socket->terminal->gate);
            const auto old_lflag = socket->terminal->shared->lflag;
            std::memcpy(socket->terminal->shared, value.data(), value.size());
            if (flush) {
                socket->terminal->line_buf.clear();
                socket->terminal->echo_buf.clear();
                socket->terminal->shared->eof_pending.store(0, std::memory_order_release);
            } else if ((old_lflag & kIcanon) && !(socket->terminal->shared->lflag & kIcanon) && !socket->terminal->line_buf.empty()) {
                to_flush.swap(socket->terminal->line_buf);
                master_sock = socket->terminal->master_socket.lock();
            }
        }
        if (!to_flush.empty() && master_sock) {
            std::lock_guard slock(master_sock->gate);
            if (!master_sock->closed && master_sock->handle) {
                static_cast<void>(host::net::send(master_sock->handle, std::as_bytes(std::span(to_flush)), 0));
            }
        }
        return std::uint64_t{0};
    });
    install("_tcgetsid", [this](auto& s, auto&) {
        if (s.x[0] > INT32_MAX) throw ServiceError{ebadf};
        const auto socket = terminal_socket(static_cast<int>(s.x[0]));
        if (!socket) throw ServiceError{enotty};
        return static_cast<std::uint64_t>(terminal_session_id(*socket->terminal->shared));
    });
    install("_tcgetpgrp", [this](auto& s, auto&) {
        if (s.x[0] > INT32_MAX) throw ServiceError{ebadf};
        const auto socket = terminal_socket(static_cast<int>(s.x[0]));
        if (!socket) throw ServiceError{enotty};
        const auto group = foreground_group(*socket->terminal->shared);
        if (!group && !socket->terminal_master) throw ServiceError{enotty};
        return static_cast<std::uint64_t>(group);
    });
    install("_tcsetpgrp", [this](auto& s, auto&) {
        if (s.x[0] > INT32_MAX) throw ServiceError{ebadf};
        const auto socket = terminal_socket(static_cast<int>(s.x[0]));
        if (!socket) throw ServiceError{enotty};
        set_foreground(*socket->terminal->shared, static_cast<std::uint32_t>(s.x[1]));
        return std::uint64_t{0};
    });
}

} // namespace alchemy
