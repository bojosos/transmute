// Darwin process model of DarwinServices: pipes, the fork/vfork emulation,
// posix_spawn, exec*, wait*, kill, popen, system and identity
// (docs/ALCHEMY_PROCESS.md). Part of DarwinServices::Impl (services_impl.hpp,
// one of its translation units); the host machinery is launch.cpp.
#include "alchemy/darwin/libsystem/services_impl.hpp"
#include "alchemy/darwin/libsystem/process/fork_snapshot.hpp"
#include "alchemy/darwin/libsystem/process/signal_frame.hpp"
#include "alchemy/deferred_frameworks.hpp"

namespace alchemy {

namespace {

constexpr std::uint32_t echild = 10, eagain_error = 35, esrch_error = 3, enotsup_error = 45, eintr_error = 4,
    enoexec_error = 8, eperm_error = 1;

// Darwin signals whose default action is to ignore them / to stop the process.
bool signal_ignored_by_default(std::uint64_t signal) { return signal == 16 || signal == 19 || signal == 20 || signal == 23 || signal == 28 || signal == 29; }
bool signal_stops_by_default(std::uint64_t signal) { return signal == 17 || signal == 18 || signal == 21 || signal == 22; }

// Ends the child side of an emulated fork (exec, _exit or a fatal fault). Not a
// std::exception: no handler between the child's call and its thread catches it.
struct ForkChildEnd {};
struct ForkChildViolation { std::string message; };

std::vector<std::string> host_environment_strings() { return host::process::environment_block(); }

std::vector<std::string> read_guest_strings(const transmute::GuestMemory& m, std::uint64_t vector) {
    std::vector<std::string> result;
    if (!vector) return result;
    for (std::uint64_t index = 0; index < 65536; ++index) {
        const auto slot = add(vector, index * 8);
        validate(m, slot, 8, false);
        const auto item = m.read64(slot);
        if (!item) return result;
        result.push_back(text(m, item));
    }
    throw ServiceError{7};   // E2BIG
}

// A Go libc call runs on the pthread's system stack, with the goroutine
// suspended on a different stack in a private VM mapping. After the child
// returns through asmcgocall it reuses those same goroutine frames for exec.
// The parent must return through the original frames, not the child's.
// Recognize the arm64 syscallN_trampoline and asmcgocall save records and
// cross-check them against g.sched. Never roll back the entire Go heap.
using SavedRange = std::pair<std::uint64_t, std::vector<std::uint8_t>>;
std::optional<SavedRange> fork_goroutine_stack(
        const transmute::CpuState& s, transmute::GuestMemory& memory,
        const DarwinVmSpace& space, const std::vector<ImageRuntimeInfo>& images, std::uint64_t top) {
    if (s.x[20] != s.sp + 16 || top - s.sp < 64 || !s.x[28]) return {};
    bool go = false;
    for (const auto& image : images) {
        if (s.x[30] < image.begin || s.x[30] >= image.end) continue;
        for (const auto& section : image.sections) if (section.name == "__gopclntab") go = true;
    }
    if (!go) return {};
    // syscallN_trampoline keeps its 32-byte frame in x20. The caller
    // saves a pointer to g and the depth of its stack above that frame.
    const auto saved = s.x[20] + 32;
    const auto g = memory.read64(saved), depth = memory.read64(saved + 8);
    if (!g || g == s.x[28] || (g & 7) || !depth || (depth & 15) || depth > 16 * 1024 * 1024)
        return {};
    try {
        validate(memory, g, 80, false);
        validate(memory, s.x[28], 56, false);
    } catch (const ServiceError&) { return {}; }
    const auto lo = memory.read64(g), hi = memory.read64(g + 8);
    if (lo >= hi || (lo & 15) || (hi & 15) || depth > hi - lo) return {};
    const auto sp = hi - depth;
    constexpr auto machine = 48, sched_sp = 56, sched_g = 72;
    if (memory.read64(g + sched_sp) != sp || memory.read64(g + sched_g) != g ||
        memory.read64(g + machine) != memory.read64(s.x[28] + machine) ||
        s.x[19] < sp || s.x[19] >= hi) return {}; // x19 is the caller's libcCallInfo
    if (!ForkSnapshot::private_stack(space, sp, hi)) throw ServiceError{enotsup_error};
    SavedRange range{sp, std::vector<std::uint8_t>(static_cast<std::size_t>(depth))};
    memory.read_bytes(sp, range.second);
    return range;
}

// The host process of a child (launch.cpp hands it over as an opaque pointer).
host::Handle child_process(void* process) { return host::Handle{reinterpret_cast<std::uintptr_t>(process)}; }
// Whether a child's host process has ended, and its exit code.
std::optional<std::uint32_t> ended_child(void* process) {
    if (!process) return std::nullopt;
    const auto code = host::process::exit_code(child_process(process));
    return code ? std::optional<std::uint32_t>(*code) : std::nullopt;
}

// libSystem calls the child side of an emulated fork may make before exec:
// descriptor, directory, signal-disposition and exec operations, plus pure
// memory/string helpers, read-only queries and output.
bool fork_child_may_call(std::string_view symbol) {
    static const std::set<std::string, std::less<>> allowed{
        "___error", "_malloc", "_calloc", "_realloc", "_free", "_malloc_size", "_posix_memalign",
        "_memcpy", "_memmove", "_memset", "_bzero", "___bzero", "_bcopy", "_memcmp", "_memchr", "_memset_pattern16",
        "_strlen", "_strnlen", "_strcmp", "_strncmp", "_strcpy", "_strncpy", "_strcat", "_strlcpy", "_strlcat",
        "_strchr", "_strrchr", "_strstr", "_strdup", "_strerror", "_strerror_r", "_atoi", "_strtol", "_strtoll",
        "_strtoul", "_strtoull", "_snprintf", "_vsnprintf", "_sprintf", "_vsprintf", "_strcasecmp", "_strncasecmp",
        "___memcpy_chk", "___memmove_chk", "___memset_chk", "___strcpy_chk", "___strlcpy_chk", "___strncpy_chk",
        "___strcat_chk", "___snprintf_chk", "___vsnprintf_chk", "___sprintf_chk", "___stack_chk_fail", "___chkstk_darwin",
        "__tlv_bootstrap", "_pthread_self", "_pthread_main_np", "_pthread_getspecific", "_pthread_setspecific",
        "_mach_absolute_time", "_mach_timebase_info",
        "___thread_selfid", "_pthread_threadid_np", "_pthread_self_is_exiting_np",
        "_close", "_close$NOCANCEL", "_dup", "_dup2", "_fcntl", "_fcntl$NOCANCEL", "_open", "_open$NOCANCEL", "_openat",
        "_open_with_subsystem", "_stat_with_subsystem",
        "_read", "_read$NOCANCEL", "_write", "_write$NOCANCEL", "_ioctl", "_pipe", "_isatty", "_lseek",
        "_fstat", "_fstat$INODE64", "_fstat64", "_stat", "_stat$INODE64", "_stat64", "_lstat", "_lstat$INODE64",
        "_access", "_faccessat", "_readlink", "_getdtablesize", "_sysconf", "_getrlimit", "_setrlimit",
        "_opendir", "_readdir", "_readdir$INODE64", "_closedir", "_dirfd", "_fdopendir",
        "_basename_r", "_dirname_r",
        "_chdir", "_fchdir", "_getcwd", "_umask",
        "_getpid", "_getppid", "_getuid", "_geteuid", "_getgid", "_getegid", "_getpgrp", "_getpgid", "_getsid",
        "_setsid", "_setpgid", "_setpgrp", "_setgroups", "_setuid", "_seteuid", "_setreuid", "_setgid", "_setegid",
        "_setregid", "_initgroups", "_getenv", "_setenv", "_unsetenv", "__NSGetEnviron",
        "_signal", "_sigaction", "_sigprocmask", "_pthread_sigmask", "_sigemptyset", "_sigfillset", "_sigaddset",
        "_sigdelset", "_sigismember", "_raise", "_sigpending", "_abort",
        "_execve", "_execv", "_execvp", "_execvP", "_execl", "_execle", "_execlp", "_fork", "_vfork", "_proc_pidinfo",
        "_posix_spawn", "_posix_spawnp", "_waitpid", "_wait4", "_wait", "_kill",
        "_nanosleep", "_usleep", "_sleep", "_clock_gettime", "_gettimeofday", "_time", "_getitimer",
        "_printf", "_fprintf", "_vprintf", "_vfprintf", "_puts", "_fputs", "_fputc", "_putchar", "_fwrite", "_fflush",
        "_fileno", "___swbuf", "__exit", "__Exit"};
    return allowed.contains(symbol) || symbol.starts_with("_posix_spawn_file_actions_") || symbol.starts_with("_posix_spawnattr_");
}

} // namespace

struct DarwinServices::Impl::SpawnFileActions {
    // kind: 0 close, 1 dup2, 2 open, 3 inherit_np, 4 chdir_np, 5 fchdir_np
    struct Action { int kind{}; int fd{}, target{}; std::string path; std::uint64_t flags{}, mode{}; };
    std::vector<Action> actions;
};
struct DarwinServices::Impl::SpawnAttributes {
    std::uint16_t flags{};
    std::uint32_t pgroup{}, sigmask{}, sigdefault{}, qos{};
    std::optional<std::string> subsystem_root_path;
};

struct DarwinServices::Impl::ForkChild : ForkChildGuard {
    explicit ForkChild(Impl& owner) : impl(owner) {}
    Impl& impl;
    FdOverlay table;
    std::array<SignalAction, 32> actions{};
    std::set<std::uint64_t> allocations;     // child-phase malloc blocks
    std::map<std::uint64_t, StreamBuffer> stream_buffers;
    std::uint32_t pgid{}, sid{};             // inherited identity
    bool new_group{}, new_session{};         // setpgid(0, 0) / setsid() before exec
    std::uint32_t pseudo_pid{}, parent_pid{}, pending{};
    bool exec_attempted{}, spawned_any{};
    std::optional<SpawnedProcess> exec_process;
    std::string exec_program;                // guest path exec ran
    std::optional<std::uint32_t> exit_status;
    std::uint32_t fault_signal{};
    // setenv/unsetenv and credential changes before exec: the child's own.
    std::vector<std::string> environment;
    std::uint64_t environment_cell{};
    std::optional<std::array<std::uint32_t, 4>> credentials;
    void check_call(std::string_view library, std::string_view symbol) override {
        // Internal entries that stand behind allowed libSystem calls: exit's
        // cleanup, the malloc zone and __tlv_bootstrap's slow path (the first
        // use of a thread-local on the child's thread).
        if (library == "alchemy.internal" && (symbol == "__alchemy_exit_cleanup" || symbol == "__alchemy_sigreturn" || symbol.starts_with("__alchemy_zone_") ||
                                              symbol == "__alchemy_tlv_bootstrap_slow_path" ||
                                              symbol == "__alchemy_pthread_self_slow" ||
                                              symbol == "__alchemy_pthread_getspecific_slow" ||
                                              symbol.starts_with("__alchemy_os_unfair_lock_"))) return;
        if ((library == system_library || library.starts_with("/usr/lib/system/")) && fork_child_may_call(symbol)) return;
        throw ForkChildViolation{"the child called " + std::string(symbol) + (library == system_library ? std::string() : " (" + std::string(library) + ")") +
            " before exec; between fork and exec only descriptor, directory, signal-disposition, wait and exec operations are supported"};
    }
};

void DarwinServices::Impl::note_child_allocation(std::uint64_t address) { fork_child->allocations.insert(address); }

DarwinServices::Impl::StreamBuffer& DarwinServices::Impl::child_buffer(transmute::GuestMemory& memory, const Stream& value) {
    // A worker shares the FILE pointer, but must never flush or overwrite
    // the parent's pending output. Its private storage dies with the worker.
    auto& buffers = fork_child->stream_buffers;
    if (const auto found = buffers.find(value.address); found != buffers.end()) return found->second;
    auto buffer = *value.buffer;
    if (buffer.data) {
        buffer.data = allocate(buffer.size);
        buffer.owned = true;
        if (buffer.used) memory.copy_bytes(buffer.data, value.buffer->data, buffer.used);
    }
    return buffers.emplace(value.address, buffer).first->second;
}

// free/realloc on the child side: true for the child's own blocks (released
// now); a block the parent allocated is left to the parent (the child's copy
// of it ends with the exec, as after a real fork).
bool DarwinServices::Impl::child_owns_block(std::uint64_t address) { return fork_child->allocations.erase(address) != 0; }

std::array<DarwinServices::Impl::SignalAction, 32>& DarwinServices::Impl::signal_table() {
    return fork_child ? fork_child->actions : signal_actions;
}

void DarwinServices::Impl::publish_signal_masks() {
    if (!context.child_launch || fork_child) return;
    std::uint32_t caught_or_blocked = 0, ignored = 0;
    for (std::size_t signal = 1; signal < signal_actions.size(); ++signal) {
        const auto handler = signal_actions[signal].handler;
        if (handler == 1) ignored |= 1U << (signal - 1);
        else if (handler > 1) caught_or_blocked |= 1U << (signal - 1);
    }
    // Let the guest pick an eligible thread whenever a thread blocks the
    // signal. Only the guest can tell which thread may dequeue it.
    for (const auto& entry : signal_masks) caught_or_blocked |= entry.second;
    process_tree::publish_signal_masks(caught_or_blocked, ignored);
}

bool DarwinServices::Impl::deliver_parent_signals() {
    if (fork_child || !deliver_pending_signals) return false;
    const auto identity = context.current_thread()->identity;
    std::uint32_t mask;
    {
        std::lock_guard lock(mutex);
        mask = signal_masks[identity];
        if (!(process_tree::pending_parent_signals() & ~mask)) return false;
    }
    return deliver_pending_signals(mask);
}

bool DarwinServices::Impl::child_signal_checkpoint() {
    return context.child_launch && !fork_child && process_tree::child_checkpoint() && deliver_parent_signals();
}

void DarwinServices::Impl::discard_pending_signal(std::uint64_t signal) {
    const auto bit = ~(1U << (signal - 1));
    if (fork_child) {
        fork_child->pending &= bit;
        return;
    }
    process_pending &= bit;
    if (context.child_launch) static_cast<void>(process_tree::take_parent_signal(~bit));
    for (auto& [identity, pending] : thread_pending) { static_cast<void>(identity); pending &= bit; }
}

std::uint32_t DarwinServices::Impl::pending_for_thread(std::uint64_t identity) {
    if (fork_child) return fork_child->pending;
    const auto found = thread_pending.find(identity);
    const auto external = context.child_launch ? process_tree::pending_parent_signals() : 0U;
    return process_pending | external | (found == thread_pending.end() ? 0U : found->second);
}

bool DarwinServices::Impl::take_pending_signal(std::uint64_t identity, std::uint32_t bit, bool& from_parent) {
    auto& own = fork_child ? fork_child->pending : thread_pending[identity];
    if (own & bit) {
        own &= ~bit;
        return true;
    }
    // A concurrent SIGCONT can withdraw a pending stop (and vice versa)
    // between our readiness check and this atomic claim.
    from_parent = context.child_launch && !fork_child && process_tree::take_parent_signal(bit);
    const bool ready = from_parent || (process_pending & bit);
    process_pending &= ~bit;
    return ready;
}

std::uint64_t DarwinServices::Impl::environment_location(transmute::GuestMemory& memory) {
    if (!fork_child) return environment_cell;
    if (!fork_child->environment_cell) publish_environment(memory);
    return fork_child->environment_cell;
}

std::vector<std::string>& DarwinServices::Impl::mutable_environment(transmute::GuestMemory& memory) {
    // A caller can replace *_NSGetEnviron() with its own null-terminated
    // array. Import it before applying setenv or unsetenv.
    auto& entries = fork_child ? fork_child->environment : context.environment;
    const auto cell = fork_child ? fork_child->environment_cell : environment_cell;
    if (cell) {
        const auto vector = memory.read64(cell);
        if (fork_child || !environment_array || vector != environment_array) {
            entries = read_guest_strings(memory, vector);
            // A caller may restore the previous table after an exec
            // failure. Do not reuse it for mutations of a replacement.
            if (!fork_child) environment_array = environment_capacity = 0;
        }
    }
    return entries;
}

void DarwinServices::Impl::publish_environment(transmute::GuestMemory& memory) {
    if (!fork_child) { update_environment(); return; }
    // The worker shares the parent's address space. Copy the strings too:
    // even an in-place edit through the child's char** must stay local.
    // allocate() tracks these blocks for release when the worker finishes.
    const auto& entries = fork_child->environment;
    const auto table_size = (entries.size() + 1) * 8;
    auto size = table_size;
    for (const auto& entry : entries) size += entry.size() + 1;
    const auto vector = allocate(size);
    auto next = vector + table_size;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        memory.write64(vector + i * 8, next);
        put_text(memory, next, entries[i]);
        next += entries[i].size() + 1;
    }
    memory.write64(vector + entries.size() * 8, 0);
    if (!fork_child->environment_cell) fork_child->environment_cell = allocate(8);
    memory.write64(fork_child->environment_cell, vector);
}

std::array<std::uint32_t, 4> DarwinServices::Impl::current_credentials() const {
    if (fork_child && fork_child->credentials) return *fork_child->credentials;
    return {credential_ids[0].load(), credential_ids[1].load(), credential_ids[2].load(), credential_ids[3].load()};
}

void DarwinServices::Impl::set_credential(std::size_t index, std::uint32_t value) {
    if (fork_child) {
        if (!fork_child->credentials) fork_child->credentials = current_credentials();
        (*fork_child->credentials)[index] = value;
        return;
    }
    credential_ids[index] = value;
}

std::uint32_t DarwinServices::Impl::process_id() const {
    if (fork_child) return fork_child->pseudo_pid;
    if (own_pid) return own_pid;
    return host::process::current_pid();
}

bool DarwinServices::Impl::fork_child_handles_exit() const noexcept { return fork_child != nullptr; }

void DarwinServices::Impl::release_overlay_locks(int descriptor) {
    // A temporary posix_spawn file-action overlay is not a close by the caller.
    if (!fork_child || overlay != &fork_child->table || !record_locks::any_held()) return;
    const auto found = overlay->slots.find(descriptor);
    if (found == overlay->slots.end() || !found->second.file) return;
    const auto& file = *found->second.file;
    std::lock_guard lock(file.mutex);
    release_record_locks(file);
}

void DarwinServices::Impl::fork_child_exit(std::uint32_t status) {
    if (!fork_child) throw ServiceError{enosys};
    fork_child->exit_status = status & 0xff;
    throw ForkChildEnd{};
}

void DarwinServices::Impl::fork_child_signal(std::uint32_t signal) {
    // The pre-exec worker shares the parent's engine. Stop just that worker
    // and let the parent collect the signal through waitpid.
    fork_child->fault_signal = signal;
    throw ForkChildEnd{};
}

void DarwinServices::Impl::fatal_signal(std::uint32_t signal, const std::string& reason) {
    if (fork_child) fork_child_signal(signal);
    if constexpr (!engine_can_stop<transmute::ReferenceEngine>) {
        // The reference engine wraps exceptions leaving a synthetic call.
        // Preserve the signal for a waiting parent or the shell here.
        std::cout.flush();
        std::cerr << "alchemy: guest terminated by signal " << signal << ": " << reason << std::endl;
        host::process::terminate_self(context.child_launch ? child_signal_exit_marker | signal : 128U + signal);
    } else {
        terminate_by_signal(static_cast<int>(signal), reason);
    }
}

ExecEnvironment DarwinServices::Impl::exec_environment() {
    static const auto host = host_environment_strings();
    ExecEnvironment result;
    result.map_path = [this](std::string_view value) {
        try { return translate_path(value); }
        catch (const ServiceError& error) { throw ProcessError(error.value, std::string(value) + ": invalid path"); }
    };
    result.main_executable = context.executable;
    result.host_environment = host;
    const auto ids = current_credentials();
    result.user_id = ids[1];
    result.group_id = ids[3];
    return result;
}

// ---- pipes ----------------------------------------------------------------------------------
std::array<int, 2> DarwinServices::Impl::create_pipe(bool cloexec, PopenEnd parent_end) {
    const auto ends = host::files::create_pipe();
    if (!ends) throw ServiceError{file_failure(ends.error())};
    const auto read_native = ends->read, write_native = ends->write;
    auto make = [&](host::Handle native, bool reading) {
        auto record = std::make_shared<File>();
        record->native = native; record->pipe = true;
        record->readable = reading; record->writable = !reading; record->flags = reading ? 0 : 1;
        record->cloexec = cloexec;
        record->popen_endpoint = parent_end == (reading ? PopenEnd::reader : PopenEnd::writer);
        return record;
    };
    auto reader = make(read_native, true), writer = make(write_native, false);
    const auto first = add_file(std::move(reader));
    try { return {first, add_file(std::move(writer))}; }
    catch (...) { static_cast<void>(close(first)); throw; }
}

std::uint64_t DarwinServices::Impl::pipe_available(const std::shared_ptr<File>& record) {
    std::lock_guard lock(record->mutex);
    if (record->closed || !record->native || !record->readable) return 0;
    const auto available = host::files::pipe_available(record->native);
    return available ? *available : 0;
}

std::uint16_t DarwinServices::Impl::pipe_ready(const std::shared_ptr<File>& record, std::uint16_t events, std::uint64_t* write_hint) {
    std::lock_guard lock(record->mutex);
    if (record->closed || !record->native) return 32;   // POLLNVAL
    if (!record->readable) {
        const auto room = host::files::pipe_space(record->native);
        if (!room) return room.error() == host::Error::broken_pipe ? 16 : 8;   // POLLHUP or POLLERR
        if (write_hint) *write_hint = *room;
        // XNU's pipe_select and EVFILT_WRITE use PIPE_BUF as the low water mark.
        return *room >= pipe_buf ? static_cast<std::uint16_t>(events & (4 | 0x100)) : 0;
    }
    const auto available = host::files::pipe_available(record->native);
    if (!available) return static_cast<std::uint16_t>(16 | (events & (1 | 0x40)));   // every writer closed: POLLHUP, read returns 0
    return *available ? static_cast<std::uint16_t>(events & (1 | 0x40)) : 0;
}

std::uint64_t DarwinServices::Impl::pipe_read(transmute::GuestMemory& memory, const std::shared_ptr<File>& record,
    std::uint64_t address, std::uint64_t size) {
    validate(memory, address, size, true);
    if (!size) return 0;
    auto delay = std::chrono::microseconds(0);
    for (;;) {
        {
            // The descriptor lock is held only while data is ready, never across a
            // wait: close() from another thread must not block behind a reader.
            std::lock_guard lock(record->mutex);
            if (record->closed || !record->native) throw ServiceError{ebadf};
            const auto available = host::files::pipe_available(record->native);
            if (!available) {
                if (available.error() == host::Error::broken_pipe) return 0;
                throw ServiceError{file_failure(available.error())};
            }
            if (*available) {
                std::vector<std::uint8_t> bytes(static_cast<std::size_t>(std::min<std::uint64_t>({size, *available, 1U << 20})));
                // A pipe whose writers are gone reads end of file.
                const auto received = host::files::read(record->native, std::as_writable_bytes(std::span(bytes.data(), bytes.size())));
                if (!received) throw ServiceError{file_failure(received.error())};
                memory.write_bytes(address, std::span(bytes.data(), *received));
                return *received;
            }
        }
        if (record->stream_status->load() & 4) throw ServiceError{eagain_error};
        if (process_exiting(context)) throw ServiceError{89};
        if (delay.count()) std::this_thread::sleep_for(delay); else std::this_thread::yield();
        delay = std::min<std::chrono::microseconds>(delay * 2 + std::chrono::microseconds(100), std::chrono::milliseconds(10));
    }
}

std::uint64_t DarwinServices::Impl::pipe_write(transmute::GuestMemory& memory, const std::shared_ptr<File>& record,
    std::uint64_t address, std::uint64_t size) {
    validate(memory, address, size, false);
    std::uint64_t total = 0;
    std::vector<std::uint8_t> bytes;
    while (total < size) {
        bytes.resize(static_cast<std::size_t>(std::min<std::uint64_t>(size - total, 1U << 20)));
        memory.read_bytes(address + total, bytes);
        // The byte writer also handles nonblocking stdio. Its first partial
        // transfer completes the syscall, even if a later call would block.
        const auto [written, error] = write_file_bytes(record, -1, bytes);
        total += written;
        if (error || written != bytes.size()) {
            if (!total && error) throw ServiceError{error};
            break;
        }
    }
    return total;
}

// ---- the process_tree record (proc_pidinfo, sysctl and Mach IPC of other processes) ------------------
void DarwinServices::Impl::publish_identity() {
    process_tree::Record record;
    record.pid = process_id(); record.ppid = own_ppid; record.pgid = own_pgid; record.sid = own_sid;
    const auto ids = current_credentials();
    record.uid = ids[1]; record.gid = ids[3];
    if (!context.executable.empty()) record.path = guest_path_string(context.executable);
    std::lock_guard cwd_lock(mutex);
    record.cwd = guest_path_string(context.working_directory);
    if (const auto previous = process_tree::self(); previous && previous->pid == record.pid) {
        record.pidversion = previous->pidversion; record.host_pid = previous->host_pid;
        record.start_seconds = previous->start_seconds; record.start_microseconds = previous->start_microseconds;
    }
    static_cast<void>(process_tree::publish(std::move(record)));
    process_tree::accept_child_signals();
}

std::uint32_t DarwinServices::Impl::terminal_sid() const {
    if (!fork_child) return own_sid;
    return fork_child->new_session ? fork_child->pseudo_pid : fork_child->sid;
}

bool DarwinServices::Impl::terminal_group_in_session(std::uint32_t group) {
    if (group == own_pgid) return true;
    // The leader need not be our child. Check its published guest session,
    // including any setsid performed since launch.
    if (const auto leader = process_tree::lookup(group))
        return leader->pgid == group && leader->sid == own_sid;
    // A group can outlive its leader. Also cover a newly spawned child
    // whose guest image has not yet published its inherited identity.
    std::lock_guard lock(children_mutex);
    for (const auto& [pid, child] : children) {
        if (child.pgid != group || child.sid != own_sid || !child.process || child.reaped ||
            child.killed_by || ended_child(child.process)) continue;
        const auto member = process_tree::lookup(pid);
        if (!member || (member->pgid == group && member->sid == own_sid)) return true;
    }
    return false;
}

// ---- inherited state of an Alchemy child --------------------------------------------------------
static host::Handle inherited_host_stream(const ChildFd& fd) {
    if (fd.fd < 0 || fd.fd >= 3 || fd.standard != fd.fd) return {};
    using host::process::Standard;
    return host::process::standard_handle(fd.fd == 0 ? Standard::input : fd.fd == 1 ? Standard::output : Standard::error);
}

void DarwinServices::Impl::install_inherited_descriptors() {
    const auto* launch = context.child_launch.get();
    own_pid = launch && launch->pid ? launch->pid : host::process::current_pid();
    own_ppid = launch ? launch->ppid : 1;
    own_pgid = launch && launch->pgid ? launch->pgid : own_pid;
    own_sid = launch && launch->sid ? launch->sid : own_pid;
    publish_identity();
    // Create the main thread's ThreadContext (and its guest errno slot)
    // unconditionally so parent and forked/spawned child allocate it at the
    // same guest address rather than only inside the launch->signal_mask path.
    const auto main_identity = context.thread(context.main_engine())->identity;
    if (launch) {
        creation_mask = launch->umask & 0777;
        resource_limits = launch->resource_limits;
        for (std::size_t signal = 1; signal < signal_actions.size(); ++signal)
            if (launch->ignored_signals & (1U << (signal - 1))) signal_actions[signal] = SignalAction{1, 0, 0};
        signal_masks[main_identity] = launch->signal_mask & ~((1U << 8) | (1U << 16));
        publish_signal_masks();
        std::array<bool, 3> present{};
        for (const auto& fd : launch->fds) {
            if (fd.fd < 0 || fd.fd >= 4096) continue;
            if (fd.kind == ChildFdKind::handle && fd.fd < 3 && fd.standard == fd.fd &&
                fd.flags == (fd.fd == 0 ? 0U : 1U)) {
                // Only an inherited host stream with the usual access can be
                // implicit. Guest redirections retain the open file's mode,
                // offset, status flags and device identity even on fd 0..2.
                const host::Handle handle{static_cast<std::uintptr_t>(fd.handle)};
                if (host::files::kind(handle) != host::files::Kind::pipe) {
                    // dup2 installs a second reference on Linux. Windows
                    // generally uses the inherited handle itself.
                    if (handle != inherited_host_stream(fd)) host::close(handle);
                    present[static_cast<std::size_t>(fd.fd)] = true;
                    continue;
                }
            }
            if (install_descriptor(fd) && fd.fd < 3) present[static_cast<std::size_t>(fd.fd)] = true;
        }
        for (std::size_t index = 0; index < 3; ++index) if (!present[index]) closed_standard[index] = true;
        await_spawn_resume(*launch);
    }
    // The launcher's --fd descriptors (the top-level process; 3 and up).
    for (const auto& fd : context.host_descriptors)
        if (fd.fd >= 3 && fd.fd < 4096) static_cast<void>(install_descriptor(fd));
}

bool DarwinServices::Impl::install_descriptor(const ChildFd& fd) {
    auto record = std::make_shared<File>();
    record->flags = fd.flags & (3 | File::status_mask);
    record->readable = (fd.flags & 3) != 1; record->writable = (fd.flags & 3) != 0;
    if (fd.kind == ChildFdKind::handle) {
        auto handle = host::Handle{static_cast<std::uintptr_t>(fd.handle)};
        const auto type = host::files::kind(handle);
        // Duplicate only if closing the guest file would actually close
        // a host stream. Redirects already own their inherited handle.
        if (handle && handle == inherited_host_stream(fd)) {
            const auto duplicated = host::duplicate(handle);
            if (!duplicated) return false;
            handle = *duplicated;
        }
        record->native = handle;
        if (type == host::files::Kind::pipe) {
            record->pipe = true;
        } else if (type == host::files::Kind::character) {
            record->null_device = true;
            // Both virtual devices use a host null handle.
            record->path = fd.path == "/dev/zero" ? "/dev/zero" : "/dev/null";
        } else {
            record->path = utf8_path(fd.path);
            record->flock_owner = std::make_shared<FlockOwner>();
        }
    } else if (fd.kind == ChildFdKind::directory) {
        record->directory = true; record->path = utf8_path(fd.path);
        record->flags = fd.flags & File::directory_flags;
        record->readable = true; record->writable = false;
        if (const auto info = host::files::metadata(fd.path); info && info->directory)
            record->remember_directory(*info);
    } else if (fd.kind == ChildFdKind::random) {
        record->random_device = true; record->path = "/dev/urandom"; record->readable = true; record->writable = false;
    } else if (fd.kind == ChildFdKind::socket) {
        const host::OwnedHandle attributes(host::Handle{static_cast<std::uintptr_t>(fd.terminal_section)});
        const auto imported = host::net::import_socket(fd.blob);
        if (!imported) return false;
        auto socket = std::make_shared<NetworkSocket>();
        socket->session = network_session;
        socket->handle = *imported;
        socket->domain = fd.socket_domain; socket->type = fd.socket_type; socket->protocol = fd.socket_protocol;
        socket->status_flags = 2U | static_cast<std::uint32_t>(fd.flags & 4);
        { std::lock_guard lock(mutex); socket->identity = ++network_identity; }
        if (fd.terminal) {
            attach_terminal(socket, fd.terminal - 1, fd.terminal_master);
            if (socket->terminal->local || !host::sections::same(attributes.get(), socket->terminal->section))
                throw std::runtime_error("inherited PTY attributes do not match the terminal");
        }
        if (fd.terminal && !fd.terminal_master) {
            record->stream_status = std::make_shared<OpenFileStatus>(static_cast<std::uint32_t>(fd.flags & 4));
        } else {
            record->readable = record->writable = true; record->flags = 2;
        }
        record->socket = std::move(socket);
    } else return false;
    // The parent could already have changed F_SETFL since writing fd.flags.
    // Take ownership once, and use the snapshot only for legacy launches.
    if (!record->socket) record->stream_status = std::move(fd.status);
    record->initialize_status();
    std::lock_guard lock(mutex);
    files[fd.fd] = std::move(record);
    return true;
}

std::optional<std::optional<std::uint32_t>> DarwinServices::Impl::child_status(std::uint32_t pid) {
    std::lock_guard lock(children_mutex);
    const auto found = children.find(pid);
    if (found == children.end()) return std::nullopt;
    const auto& child = found->second;
    if (child.pseudo_status) return std::optional<std::uint32_t>(*child.pseudo_status);
    if (const auto code = ended_child(child.process)) {
        // ALCHEMY_TRACE_PROCESS=1: each child's end, once, with its host exit code.
        static const bool trace = [] { const auto value = host::process::environment("ALCHEMY_TRACE_PROCESS"); return value && value->starts_with("1"); }();
        static std::set<std::uint32_t> reported;
        if (trace && reported.insert(pid).second)
            std::cerr << "[alchemy process] " << process_id() << ": child " << pid << " ended (host exit code 0x" << std::hex << *code << std::dec
                      << ")" << std::endl;
        return std::optional<std::uint32_t>(darwin_wait_status(*code));
    }
    if (child.kill_certain) return std::optional<std::uint32_t>(child.killed_by & 0x7f);
    return std::optional<std::uint32_t>{};
}

// ---- children reaped before their host process has ended ------------------------------------------
// The host handle keeps the pid from being reused and the pid stays out of
// kill(); a host thread-pool callback closes the handle when the process has
// really exited (never on a guest thread, under no lock held across guest
// calls). The child's own process-tree record and Mach broker registration
// end with its process, as for any child.
void DarwinServices::Impl::retire_child_process(void* process, std::uint32_t pid) {
    struct Watch {
        host::Handle process;
        std::uint32_t pid{};
        std::shared_ptr<EndingChildren> ending;
        std::atomic<std::uintptr_t> wait{};
    };
    const auto handle = child_process(process);
    { std::lock_guard lock(ending_children->mutex); ending_children->pids.insert(pid); }
    auto* watch = new Watch{handle, pid, ending_children};
    const auto registered = host::sync::watch_once(handle, [](void* context) {
        auto* watch = static_cast<Watch*>(context);
        // The registration stores `wait` before the process can end it here.
        while (!watch->wait.load()) std::this_thread::yield();
        { std::lock_guard lock(watch->ending->mutex); watch->ending->pids.erase(watch->pid); }
        host::sync::unwatch(host::Handle{watch->wait.load()}, false);
        host::close(watch->process);
        delete watch;
    }, watch);
    if (registered) { watch->wait.store(registered->value); return; }
    // No watch (the host refused it): wait for the end on a thread of its own.
    std::thread([watch] {
        const std::array handles{watch->process};
        static_cast<void>(host::sync::wait_any(handles, std::nullopt));
        { std::lock_guard lock(watch->ending->mutex); watch->ending->pids.erase(watch->pid); }
        host::close(watch->process);
        delete watch;
    }).detach();
}

// ---- fork/vfork emulation -------------------------------------------------------------------------
namespace {
// q0..q31 of the forking thread, when the engine accepts an initial vector state.
template <class Engine>
void set_initial_vectors(Engine& engine, const transmute::CpuState& state) {
    if constexpr (requires { engine.set_initial_vector(0u, std::array<std::uint64_t, 2>{}); })
        for (unsigned index = 0; index < 32; ++index) engine.set_initial_vector(index, state.v[index]);
}
// The table a child starts from: the caller's (process table or overlay).
template <class Impl, class Overlay>
Overlay snapshot_table(Impl& impl, std::filesystem::path cwd, std::uint64_t umask, bool for_popen = false) {
    Overlay result;
    if (Impl::overlay) { result = *Impl::overlay; return result; }
    result.cwd = std::move(cwd); result.umask = umask;
    std::lock_guard lock(impl.mutex);
    result.resource_limits = impl.resource_limits;
    for (int index = 0; index < 3; ++index) {
        if (impl.files.contains(index) || impl.closed_standard[static_cast<std::size_t>(index)]) continue;
        auto standard = std::make_shared<typename Impl::File>();
        standard->standard = index; standard->readable = index == 0; standard->writable = index != 0;
        standard->flags = index == 0 ? 0 : 1;
        standard->initialize_status();
        result.slots[index] = {std::move(standard), impl.standard_cloexec[static_cast<std::size_t>(index)]};
    }
    for (const auto& [descriptor, record] : impl.files) {
        // A later popen excludes the original pipe endpoint only. pclose can
        // free its number for reuse before the old FILE leaves the stream table.
        if (record->closed || (for_popen && record->popen_endpoint)) continue;
        result.slots[descriptor] = {record, record->cloexec};
    }
    return result;
}
} // namespace

namespace {
// Child descriptors for spawn_child from a table: every descriptor without
// close-on-exec (CLOEXEC_DEFAULT: only `inherited` ones).
template <class Overlay>
std::vector<ChildFd> child_descriptors(const Overlay& table, const std::set<int>* inherited = nullptr) {
    std::vector<ChildFd> result;
    for (const auto& [descriptor, slot] : table.slots) {
        if (inherited ? !inherited->contains(descriptor) : slot.cloexec) continue;
        const auto& record = *slot.file;
        if (record.closed) continue;
        ChildFd entry; entry.fd = descriptor;
        if (record.standard >= 0) { entry.kind = ChildFdKind::standard; entry.standard = record.standard; }
        else if (record.socket) {
            entry.kind = ChildFdKind::socket; entry.handle = static_cast<std::uint64_t>(record.socket->handle.value);
            entry.socket_domain = record.socket->domain; entry.socket_type = record.socket->type; entry.socket_protocol = record.socket->protocol;
            entry.flags = record.socket_flags() & 4;
            if (record.socket->terminal) {
                entry.flags |= record.flags & 3;
                entry.terminal = record.socket->terminal->number + 1;
                entry.terminal_master = record.socket->terminal_master;
                entry.terminal_section = record.socket->terminal->section.value;
            }
        } else if (record.directory) {
            entry.kind = ChildFdKind::directory;
            entry.path = path_text(record.path);
            entry.flags = record.open_flags() & record.directory_flags;
        } else if (record.random_device) { entry.kind = ChildFdKind::random; entry.flags = record.open_flags() & 4; }
        else if (record.queue) continue;   // kqueues are not inherited (as on Darwin)
        else if (record.native) {
            entry.kind = ChildFdKind::handle;
            entry.handle = static_cast<std::uint64_t>(record.native.value);
            entry.flags = (record.readable && record.writable ? 2 : record.writable ? 1 : 0) |
                          (record.open_flags() & record.status_mask);
            entry.path = path_text(record.path);
        } else continue;
        if (record.standard < 0 && !record.socket) entry.status = record.stream_status;
        result.push_back(std::move(entry));
    }
    return result;
}
} // namespace

DarwinServices::ForkLayout DarwinServices::prepare_fork(transmute::ReferenceEngine& engine, const ChildLaunch& launch) {
    return ForkSnapshot::prepare(engine, launch);
}

void DarwinServices::restore_fork(const ChildLaunch& launch) {
    ForkSnapshot::restore(*impl_, impl_->context.main_engine(), launch);
}

void DarwinServices::attach_fork_terminal() {
    if (!impl_->pending_fork_pty) return;
    const auto pair = std::move(*impl_->pending_fork_pty);
    impl_->pending_fork_pty.reset();
    try {
        // A guest child handler may have changed the descriptor table since
        // validation. Never redirect a replacement descriptor onto stdio.
        impl_->check_fork_pty(pair);
        static_cast<void>(impl_->close(pair.master));
        impl_->login_tty(pair.slave);
    } catch (const ServiceError& failure) {
        throw std::runtime_error("forkpty child terminal setup failed, Darwin errno " + std::to_string(failure.value));
    }
}

void DarwinServices::bind_fork_state(DarwinThreads& threads, ObjcRuntime& objc) {
    impl_->fork_threads = &threads;
    impl_->fork_objc = &objc;
}

void DarwinServices::install_image_check() {
    add_darwin_image_check(impl_->context, [weak = std::weak_ptr{impl_}](std::uint64_t begin, std::uint64_t end) {
        const auto services = weak.lock();
        if (!services || Impl::fork_child || Impl::overlay) return true;
        // AIO can still access guest memory without a second guest thread.
        // Both AIO and dispatch must be queried outside the descriptor lock.
        if (services->has_async_requests() || dispatch_has_fork_state(services->context)) return true;
        const auto inside = [=](std::uint64_t value) { return value >= begin && value < end; };
        const auto overlaps = [=](std::uint64_t address, std::uint64_t size) {
            return size > UINT64_MAX - address || (size && address < end && address + size > begin);
        };
        // Slot zero is the version of libc_hooks_t.
        const auto& hooks = services->libc_hooks.slots;
        for (std::size_t i = 1; i < hooks.size(); ++i)
            if (inside(hooks[i].load(std::memory_order_relaxed))) return true;

        std::unique_lock lock(services->mutex, std::try_to_lock);
        if (!lock || services->pending_streams || services->timer_started) return true;
        // Pending signals look up the disposition at delivery time.
        for (const auto& action : services->signal_actions)
            if (action.handler > 1 && inside(action.handler)) return true;
        for (const auto& [identity, stack] : services->alternate_stacks)
            if (stack.active || (!stack.disabled && overlaps(stack.base, stack.size))) return true;
        for (const auto& [address, state] : services->copy_states)
            if (inside(state.status_callback) || inside(state.status_context) || inside(state.quarantine)) return true;
        for (const auto& [address, stream] : services->streams) {
            // Opaque backends include funopen's cookie and callbacks. A
            // descriptor-backed FILE can retain guest storage via setvbuf.
            if (stream.backend) return true;
            std::unique_lock file_lock(*stream.lock, std::try_to_lock);
            if (!file_lock || overlaps(stream.buffer->data, stream.buffer->size)) return true;
        }
        return false;
    });
}

void DarwinServices::Impl::install_process_services() {
    // ---- portable descriptors (Mach fileports) ----
    context.export_descriptor = [this](int fd, std::uint32_t target) -> std::optional<PortableDescriptor> {
        std::shared_ptr<File> record;
        try { record = descriptor_file(fd); } catch (const ServiceError&) { return std::nullopt; }
        if (!record) return std::nullopt;
        // close and dup2 detach the slot before taking this gate. Keep it
        // until the host handle has been duplicated into the fileport.
        std::lock_guard file_lock(record->mutex);
        if (record->closed || record->queue) return std::nullopt;
        PortableDescriptor out;
        if (!record->socket) out.status = record->stream_status;
        if (record->directory) {
            out.kind = 2; out.path = path_text(record->path);
            out.flags = record->open_flags() & File::directory_flags;
            return out;
        }
        if (record->random_device) { out.kind = 3; out.flags = record->open_flags() & 4; return out; }
        if (record->socket) {
            auto blob = host::net::export_socket(record->socket->handle, target);
            if (!blob) return std::nullopt;
            out.kind = 5;
            out.blob = std::move(*blob);
            out.socket_domain = record->socket->domain; out.socket_type = record->socket->type; out.socket_protocol = record->socket->protocol;
            out.flags = record->socket->status_flags.load() & 4;
            return out;
        }
        host::Handle source;
        using host::process::Standard;
        if (record->standard >= 0)
            source = host::process::standard_handle(record->standard == 0 ? Standard::input : record->standard == 1 ? Standard::output : Standard::error);
        else if (record->native) source = record->native;
        if (!source) return std::nullopt;
        out.path = path_text(record->path);
        const auto copy = host::process::duplicate_into(source, target);
        if (!copy) return std::nullopt;
        out.kind = 1;
        out.handle = *copy;
        out.flags = (record->readable && record->writable ? 2 : record->writable ? 1 : 0) |
                    (record->open_flags() & File::status_mask);
        return out;
    };
    context.import_descriptor = [this](const PortableDescriptor& in) -> int {
        auto record = std::make_shared<File>();
        record->cloexec = true; // Darwin sys_fileport_makefd passes FP_CLOEXEC for every import.
        record->stream_status = in.status;
        record->flags = in.flags & (3 | File::status_mask);
        record->readable = (in.flags & 3) != 1; record->writable = (in.flags & 3) != 0;
        if (in.kind == 2) {
            record->directory = true; record->path = utf8_path(in.path);
            record->flags = in.flags & File::directory_flags;
            record->readable = true; record->writable = false;
        }
        else if (in.kind == 3) {
            record->random_device = true; record->path = "/dev/urandom"; record->readable = true; record->writable = false;
        }
        else if (in.kind == 1) {
            const auto handle = host::Handle{static_cast<std::uintptr_t>(in.handle)};
            const auto type = host::files::kind(handle);
            record->native = handle;
            if (type == host::files::Kind::pipe) {
                record->pipe = true;
            } else if (type == host::files::Kind::character) {
                record->null_device = true;
                record->path = in.path == "/dev/zero" ? "/dev/zero" : "/dev/null";
            } else {
                record->path = utf8_path(in.path);
                record->flock_owner = std::make_shared<FlockOwner>();
            }
        } else if (in.kind == 5) {
            const auto imported = host::net::import_socket(in.blob);
            if (!imported) return -1;
            auto socket = std::make_shared<NetworkSocket>();
            socket->session = network_session;
            socket->handle = *imported;
            socket->domain = in.socket_domain; socket->type = in.socket_type; socket->protocol = in.socket_protocol;
            socket->status_flags = 2U | static_cast<std::uint32_t>(in.flags & 4);
            { std::lock_guard lock(mutex); socket->identity = ++network_identity; }
            record->socket = std::move(socket); record->readable = record->writable = true; record->flags = 2;
        }
        else return -1;
        try { return add_file(std::move(record)); } catch (const ServiceError&) { return -1; }
    };
    // ---- identity ----
    install("_getppid", [this](auto&, auto&) { return static_cast<std::uint64_t>(fork_child ? fork_child->parent_pid : own_ppid); });
    install("_getpgrp", [this](auto&, auto&) { return static_cast<std::uint64_t>(fork_child ? fork_child->pgid : own_pgid); });
    install("_getpgid", [this](auto& s, auto&) {
        const auto pid = static_cast<std::uint32_t>(s.x[0]);
        if (!pid || pid == process_id()) return static_cast<std::uint64_t>(fork_child ? fork_child->pgid : own_pgid);
        std::lock_guard lock(children_mutex);
        const auto found = children.find(pid);
        if (found == children.end()) throw ServiceError{esrch_error};
        return static_cast<std::uint64_t>(found->second.pgid);
    });
    install("_getsid", [this](auto& s, auto&) {
        const auto pid = static_cast<std::uint32_t>(s.x[0]);
        if (!pid || pid == process_id()) return static_cast<std::uint64_t>(fork_child ? fork_child->sid : own_sid);
        std::lock_guard lock(children_mutex);
        const auto found = children.find(pid);
        if (found == children.end()) throw ServiceError{esrch_error};
        return static_cast<std::uint64_t>(found->second.sid);
    });
    install("_setpgid", [this](auto& s, auto&) {
        const auto pid = static_cast<std::uint32_t>(s.x[0]), group = static_cast<std::uint32_t>(s.x[1]);
        if (static_cast<std::int32_t>(s.x[1]) < 0) throw ServiceError{einval};
        if (fork_child && !pid) {
            // Recorded for exec: 0 makes the child its own group leader.
            if (!group) fork_child->new_group = true; else { fork_child->pgid = group; fork_child->new_group = false; }
            return std::uint64_t{0};
        }
        if (!pid || pid == process_id()) { own_pgid = group ? group : process_id(); publish_identity(); return std::uint64_t{0}; }
        std::lock_guard lock(children_mutex);
        const auto found = children.find(pid);
        if (found == children.end()) throw ServiceError{esrch_error};
        found->second.pgid = group ? group : pid;   // bookkeeping for kill(-pgid) and waitpid(-pgid)
        return std::uint64_t{0};
    });
    install("_setpgrp", [this](auto&, auto&) {
        if (fork_child) { fork_child->new_group = true; return std::uint64_t{0}; }
        own_pgid = process_id(); publish_identity(); return std::uint64_t{0};
    });
    install("_setsid", [this](auto&, auto&) {
        if (fork_child) {
            // The new session's id is the child's pid, unknown until exec creates it.
            fork_child->new_session = true; fork_child->new_group = true;
            return static_cast<std::uint64_t>(fork_child->pseudo_pid);
        }
        if (own_pgid == process_id()) throw ServiceError{eperm_error};   // a group leader cannot start a session
        own_sid = own_pgid = process_id();
        publish_identity();
        return static_cast<std::uint64_t>(own_sid);
    });

    // ---- pipes ----
    install("_pipe", [this](auto& s, auto& m) {
        validate(m, s.x[0], 8, true);
        const auto ends = create_pipe(false);
        m.write32(s.x[0], static_cast<std::uint32_t>(ends[0])); m.write32(s.x[0] + 4, static_cast<std::uint32_t>(ends[1]));
        return std::uint64_t{0};
    });

    // ---- child table helpers ----
    // Account within this guest's child table, never against unrelated host
    // processes. A launch owns a slot before any spawn file actions or guest
    // execution. Publishing transfers it atomically to the wait table.
    struct ChildSlot {
        Impl& owner;
        std::multiset<std::uint32_t>::iterator pending;
        bool published{};

        explicit ChildSlot(Impl& process) : owner(process) {
            std::scoped_lock lock(owner.mutex, owner.children_mutex);
            const auto uid = owner.current_credentials()[0];
            const auto limit = owner.nproc_soft_limit_locked();
            if (uid && limit <= 1 + owner.children.size() + owner.pending_child_uids.size()) {
                // SIG_IGN and SA_NOCLDWAIT leave no zombie. A caller that
                // never waits must still regain capacity when the child ends.
                const auto& action = owner.signal_actions[20];
                const bool discard = action.handler == 1 || (action.flags & 0x20U);
                std::erase_if(owner.children, [discard](const auto& entry) {
                    const auto& child = entry.second;
                    if (child.waitable && !discard) return false;
                    if (!child.process) return child.pseudo_status.has_value();
                    if (!ended_child(child.process)) return false;
                    host::close(child_process(child.process));
                    return true;
                });
                auto used = 1 + owner.pending_child_uids.count(uid); // this guest and launches in flight
                for (const auto& entry : owner.children) if (entry.second.creator_uid == uid) ++used;
                if (used >= limit) throw ServiceError{eagain_error};
            }
            pending = owner.pending_child_uids.insert(uid);
        }
        ChildSlot(const ChildSlot&) = delete;
        ChildSlot& operator=(const ChildSlot&) = delete;
        ~ChildSlot() {
            if (published) return;
            std::lock_guard lock(owner.children_mutex);
            owner.pending_child_uids.erase(pending);
        }
        void publish(Child child) {
            std::lock_guard lock(owner.children_mutex);
            child.creator_uid = *pending;
            owner.children[child.pid] = std::move(child);
            owner.pending_child_uids.erase(pending);
            published = true;
        }
        void publish(const SpawnedProcess& spawned, std::uint32_t pgid, std::uint32_t sid, std::string program, bool waitable) {
            Child child; child.process = spawned.process; child.pid = spawned.pid; child.pgid = pgid ? pgid : spawned.pid;
            child.sid = sid ? sid : spawned.pid;
            child.program = std::move(program); child.waitable = waitable;
            publish(std::move(child));
        }
    };
    const auto current_environment = [this] {
        std::lock_guard lock(mutex);
        if (fork_child && !fork_child->environment_cell) return fork_child->environment;
        auto& memory = context.calling_engine();
        const auto vector = memory.read64(environment_location(memory));
        if (!fork_child && vector && vector == environment_array) return context.environment;
        return read_guest_strings(memory, vector);
    };
    // The request every spawn path shares; the caller sets the target and descriptors.
    const auto base_request = [this](const std::vector<std::string>& envp) {
        SpawnRequest request;
        request.envp = envp;
        if (context.child_launch) request.subsystem_root_path = context.child_launch->subsystem_root_path;
        request.cwd = overlay ? overlay->cwd : [&] { std::lock_guard lock(mutex); return context.working_directory; }();
        request.ppid = process_id();
        request.pgid = fork_child ? fork_child->pgid : own_pgid;
        request.sid = fork_child ? fork_child->sid : own_sid;
        {
            std::lock_guard lock(mutex);
            request.umask = static_cast<std::uint32_t>(overlay ? overlay->umask : creation_mask);
            request.resource_limits = overlay ? overlay->resource_limits : resource_limits;
        }
        const auto& table = signal_table();
        for (std::size_t signal = 1; signal < table.size(); ++signal)
            if (table[signal].handler == 1) request.ignored_signals |= 1U << (signal - 1);
        { std::lock_guard lock(mutex); request.signal_mask = signal_masks[context.current_thread()->identity]; }
        // Identity: a child of a process whose real or effective user is root
        // starts as root (ALCHEMY_SUPERUSER=1), whatever environment exec passes.
        std::erase_if(request.envp, [](const std::string& entry) { return entry.starts_with("ALCHEMY_SUPERUSER="); });
        if (const auto ids = current_credentials(); superuser && (ids[0] == 0 || ids[1] == 0))
            request.envp.push_back("ALCHEMY_SUPERUSER=1");
        request.launch_options = context.launch_options;
        if (const auto root = configured_alchemy_root()) {
            request.launch_options.push_back("--root");
            request.launch_options.push_back(path_text(*root));
        }
        return request;
    };
    const auto resolve = [this](const std::string& path, std::vector<std::string> argv, std::vector<std::string>& envp,
                                ExecFallback fallback = ExecFallback::none) {
        try {
            auto target = resolve_exec(path, std::move(argv), envp, exec_environment(), fallback);
            if (target.tool == "env") {
                // env with no utility prints the environment: the shell tool does it.
                std::vector<std::string> argument_vector{"sh", "-c", "env"};
                target.argv = std::move(argument_vector);
                target.tool = "sh";
            }
            if (target.tool == "sh") target.host_program = context.executable;   // python alias hint for the shell
            return target;
        } catch (const ProcessError& error) {
            if (error.error() == enoexec_error || error.error() == eacces)
                std::cerr << "alchemy: exec " << path << ": " << error.what() << std::endl;
            throw ServiceError{error.error()};
        }
    };
    // Replaces this process image: the new image keeps this pid (spec pid);
    // every other thread stops; this process waits for it and exits with its status.
    const auto exec_in_place = [this](SpawnRequest request) -> std::uint64_t {
        request.pid = process_id(); request.ppid = own_ppid; request.pgid = own_pgid; request.sid = own_sid;
        SpawnedProcess spawned;
        try { spawned = spawn_child(request); }
        catch (const ProcessError& error) { throw ServiceError{error.error()}; }
        // Only a successful exec releases the old image's SysV attachments.
        // Our host process remains alive to relay the new image's exit code.
        detach_sysv_for_exec();
        std::cout.flush(); std::cerr.flush();
        // Other threads of the old image never run again.
        host::process::suspend_other_threads();
        // Ends as soon as the new image has ended, not once the host has torn it down.
        host::process::terminate_self(host::process::wait_exit(child_process(spawned.process)).value_or(0));
    };
    // An exec replacing a synchronous fork worker already has the fork's
    // reservation. Its waiting parent publishes the real pid after handoff.
    const auto start = [this](SpawnRequest& request, const std::string& program, ChildSlot* slot) {
        // Every child: services children reach (the Mach bootstrap broker) start listening first.
        if (context.spawn_starting) context.spawn_starting(0);
        SpawnedProcess spawned;
        try { spawned = spawn_child(request); }
        catch (const ProcessError& error) {
            std::cerr << "alchemy: cannot start " << program << ": " << error.what() << std::endl;
            throw ServiceError{error.error()};
        }
        const auto pgid = request.new_group ? spawned.pid : request.pgid;
        if (slot) slot->publish(spawned, pgid, request.sid, program, fork_child == nullptr);
        if (fork_child) fork_child->spawned_any = true;
        return spawned;
    };

    // ---- exec ----
    const auto execute = [this, base_request, resolve, exec_in_place, start](transmute::GuestMemory& m,
        const std::string& path, std::vector<std::string> argv, std::vector<std::string> envp,
        ExecFallback fallback = ExecFallback::none) -> std::uint64_t {
        if (fork_child) fork_child->exec_attempted = true;   // a failed exec may end in _exit
        auto request = base_request(envp);
        request.target = resolve(path, std::move(argv), request.envp, fallback);
        if (fork_child) {
            // The child side of an emulated fork: the real child process starts here.
            request.ppid = fork_child->parent_pid;
            request.fds = child_descriptors(fork_child->table);
            request.new_group = fork_child->new_group; request.new_session = fork_child->new_session;
            if (fork_child->new_group) request.pgid = 0;
            if (fork_child->new_session) request.sid = 0;
            auto spawned = start(request, path, nullptr);
            fork_child->exec_process = spawned;
            fork_child->exec_program = path;
            throw ForkChildEnd{};
        }
        static_cast<void>(m);
        FdOverlay table = snapshot_table<Impl, FdOverlay>(*this, request.cwd, request.umask);
        request.fds = child_descriptors(table);
        return exec_in_place(std::move(request));
    };
    install("_execve", [execute](auto& s, auto& m) -> std::uint64_t {
        const auto path = text(m, s.x[0]);
        auto envp = read_guest_strings(m, s.x[2]);
        return execute(m, path, read_guest_strings(m, s.x[1]), std::move(envp));
    });
    install("_execv", [execute, current_environment](auto& s, auto& m) -> std::uint64_t {
        return execute(m, text(m, s.x[0]), read_guest_strings(m, s.x[1]), current_environment());
    });
    const auto find_program = [this](const std::string& file, const std::vector<std::string>& search) {
        // PATH lookup is part of the exec attempt even when it fails before
        // creating a child. The caller may report errno and then use _exit.
        if (fork_child) fork_child->exec_attempted = true;
        try { return search_path(file, search, exec_environment()); }
        catch (const ProcessError& error) { throw ServiceError{error.error()}; }
    };
    for (const auto name : {"_execvp", "_execvP"}) install(name, [find_program, execute, current_environment,
        searched = std::string_view(name) == "_execvP"](auto& s, auto& m) -> std::uint64_t {
        auto envp = current_environment();
        const auto file = text(m, s.x[0]);
        auto search = envp;
        if (searched) { std::erase_if(search, [](const std::string& entry) { return entry.starts_with("PATH="); }); search.push_back("PATH=" + text(m, s.x[1])); }
        const auto path = find_program(file, search);
        return execute(m, path, read_guest_strings(m, s.x[searched ? 2 : 1]), std::move(envp), ExecFallback::shell);
    });
    // execl(path, arg0, ...), execle(path, arg0, ..., NULL, envp), execlp(file, arg0, ...):
    // Apple ARM64 passes the variadic arguments in 8-byte stack slots.
    for (const auto name : {"_execl", "_execle", "_execlp"}) install(name, [find_program, execute, current_environment,
        kind = std::string_view(name)](auto& s, auto& m) -> std::uint64_t {
        std::vector<std::string> argv;
        if (s.x[1]) argv.push_back(text(m, s.x[1]));
        std::uint64_t slot = s.sp;
        if (s.x[1]) {
            for (;;) {
                validate(m, slot, 8, false);
                const auto item = m.read64(slot);
                slot = add(slot, 8);
                if (!item) break;
                if (argv.size() >= 65535) throw ServiceError{7}; // E2BIG, same limit as read_guest_strings
                argv.push_back(text(m, item));
            }
        }
        // A null arg0 is the terminator itself. In that case the first
        // variadic slot is already the environment pointer.
        if (kind == "_execle") validate(m, slot, 8, false);
        auto envp = kind == "_execle" ? read_guest_strings(m, m.read64(slot)) : current_environment();
        auto path = text(m, s.x[0]);
        if (kind == "_execlp") path = find_program(path, envp);
        return execute(m, path, std::move(argv), std::move(envp),
                       kind == "_execlp" ? ExecFallback::shell : ExecFallback::none);
    });

    // ---- fork / vfork ----
    const auto discard_child_exit = [this] {
        std::lock_guard lock(mutex);
        const auto& action = signal_table()[20]; // SIGCHLD
        return action.handler == 1 || (action.flags & 0x20U); // SIG_IGN or SA_NOCLDWAIT
    };
    using ForkHandlers = std::span<const DarwinThreads::ForkHandler>;
    using ForkPhase = DarwinThreads::ForkPhase;
    const auto worker_fork = [this, discard_child_exit, current_environment]
            (transmute::CpuState& s, transmute::GuestMemory& m, ForkHandlers handlers, ChildSlot& slot) -> std::uint64_t {
        auto& parent_engine = context.calling_engine();
        // The stack above the caller's SP is restored after the child: the
        // child's writes to the frames it shares with the parent stay private.
        const auto region = m.query_region(s.sp);
        if (!region || s.sp < region->base || s.sp > region->base + region->size) throw ServiceError{enosys};
        const auto top = region->base + region->size;
        std::vector<std::uint8_t> stack(static_cast<std::size_t>(top - s.sp));
        m.read_bytes(s.sp, stack);

        auto child = std::make_shared<ForkChild>(*this);
        child->environment = current_environment();
        {
            std::filesystem::path cwd; std::uint64_t mask;
            { std::lock_guard lock(mutex); cwd = context.working_directory; mask = creation_mask; }
            child->table = snapshot_table<Impl, FdOverlay>(*this, cwd, mask);
        }
        child->parent_pid = process_id();
        child->pgid = fork_child ? fork_child->pgid : own_pgid;
        child->sid = fork_child ? fork_child->sid : own_sid;
        { std::lock_guard lock(children_mutex); child->pseudo_pid = next_pseudo_pid; next_pseudo_pid += 2; }

#ifdef ALCHEMY_WITH_GUI
        DeferredFrameworks::complete(context, "providers: fork");
#endif
        // A small single-threaded program may also finish in the worker.
        // Save its mutable image and live malloc blocks while it is paused.
        // Keep the exec-only contract for other address spaces: in particular
        // never roll another thread's writes or a shared mapping back.
        const auto parent_thread = context.current_thread();
        const auto caller = parent_thread->identity;
        const auto images = context.images();
        std::vector<SavedRange> saved;
        if (auto goroutine = fork_goroutine_stack(s, m, vm_space, images, top))
            saved.push_back(std::move(*goroutine));
        // A compiled caller can keep a TLV pointer across fork. Use the
        // existing block at that address for both cached and fresh accesses,
        // then restore it before letting the caller run again.
        for (const auto& [module, base] : parent_thread->tls_blocks) {
            const auto size = ForkSnapshot::tls_size(images, module);
            auto& bytes = saved.emplace_back(base, std::vector<std::uint8_t>(static_cast<std::size_t>(size))).second;
            m.read_bytes(base, bytes);
        }
        const auto snapshot = [&]() -> const char* {
            const auto identities = context.thread_identities();
            std::uint64_t helper = 0;
            { std::lock_guard lock(mutex); helper = timer_helper; }
            const bool only_self_and_timer = helper && helper != parent_thread->identity && identities.size() == 2 &&
                std::ranges::any_of(identities, [helper](auto id) { return id == helper; });
            if (identities.size() != 1 && !only_self_and_timer) return "multiple guest threads";
            if (vm_space.intersects(0, UINT64_MAX)) return "active VM mappings";
            { std::lock_guard lock(mutex); if (!mappings.empty()) return "active file mappings"; }
            if (images.empty()) return "missing loaded image metadata";
            std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
            for (const auto& image : images) {
                if (image.sections.empty()) return "missing image section metadata";
                for (const auto& section : image.sections) {
                    if (!section.size) continue;
                    const auto info = m.query_region(section.address);
                    if (!info) return "unmapped image section";
                    if (info->writable) ranges.emplace_back(section.address, section.size);
                    if (ranges.size() > 4096) return "too many private ranges";
                }
            }
            if (!allocations.fork_ranges(ranges, 4096)) return "too many private ranges";
            std::uint64_t remaining = 16 * 1024 * 1024;
            for (const auto& [address, size] : ranges) {
                if (!size) continue;
                const auto info = m.query_region(address);
                if (size > remaining) return "private data exceeds 16 MiB";
                if (!info || !info->readable || !info->writable ||
                    size > info->base + info->size - address) return "inaccessible private range";
                remaining -= size;
            }
            for (const auto& [address, size] : ranges) {
                if (!size) continue;
                auto& bytes = saved.emplace_back(address, std::vector<std::uint8_t>(static_cast<std::size_t>(size))).second;
                m.read_bytes(address, bytes);
            }
            return nullptr;
        };
        const auto isolation_error = snapshot();
        const bool child_callbacks = std::any_of(handlers.begin(), handlers.end(), [](const auto& h) { return h.child != 0; });
        // A pre-exec worker can share the caller's memory. Never let a child
        // handler modify private data that the worker cannot restore.
        if (child_callbacks && isolation_error) throw ServiceError{enotsup_error};
        auto worker = EngineAdapter(parent_engine).create_worker(s.x[30], 0, 256 * 1024);
        worker->set_instruction_limit(context.instruction_limit);
        for (unsigned index = 1; index < 31; ++index) worker->set_initial_register(index, s.x[index]);
        worker->set_initial_register(0, 0);   // fork() returns 0 in the child
        try { worker->set_initial_stack_pointer(s.sp); }
        catch (const std::runtime_error&) {
            // The reference engine keeps every thread on its own stack.
            std::cerr << "alchemy: fork emulation needs an engine that runs a thread on its parent's stack "
                         "(alchemy-fx); fork() fails with ENOSYS" << std::endl;
            throw ServiceError{enosys};
        }
        set_initial_vectors(*worker, s);
        const auto child_thread = context.thread(*worker);
        const auto child_identity = child_thread->identity;
        {
            std::lock_guard lock(mutex);
            child->actions = signal_table();
            signal_masks[child_identity] = signal_masks[caller];
            if (const auto found = alternate_stacks.find(caller); found != alternate_stacks.end())
                alternate_stacks[child_identity] = found->second;
        }
        std::string failure;
        bool stopped = false;
        std::thread host([&] {
            const auto previous_overlay = overlay;
            const auto previous_child = fork_child;
            auto& guard = ProcessContext::fork_child_guard();
            const auto previous_guard = guard;
            overlay = &child->table; fork_child = child.get(); guard = child.get();
            const record_locks::ForkOwner lock_owner(child->pseudo_pid, child->parent_pid);
            try {
                // Runtimes such as Go read TPIDRRO_EL0 as soon as fork returns,
                // before making any pthread calls. Do this on the worker host
                // thread, and never write the caller's slots while preparing exec.
                child_thread->key_values = parent_thread->key_values;
                child_thread->tls_blocks = parent_thread->tls_blocks;
                m.write32(child_thread->errno_address, m.read32(parent_thread->errno_address));
                if (parent_thread->pthread_storage) {
                    std::array<std::uint8_t, ThreadContext::pthread_storage_size> bytes;
                    m.read_bytes(parent_thread->pthread_storage, bytes);
                    const auto count = std::max(ThreadContext::objc_inline_count, parent_thread->objc_initializing_depth);
                    const auto extra = (count - ThreadContext::objc_inline_count) * 8ULL;
                    // This in-process child keeps the parent's public pthread_t
                    // but needs a private TSD and a distinct direct ID.
                    child_thread->pthread_storage = context.allocate_guest(bytes.size() + extra + 16, 16) + 16;
                    m.write64(child_thread->pthread_storage - 8, ThreadContext::darwin_id(child_thread->identity));
                    m.write_bytes(child_thread->pthread_storage, bytes);
                    if (parent_thread->owns_objc_storage(m)) {
                        child_thread->bind_objc_storage(m, count);
                        if (extra) {
                            const auto entries = child_thread->pthread_storage + ThreadContext::objc_offset + ThreadContext::objc_entries_offset;
                            m.copy_bytes(entries, parent_thread->objc_initializing_array, count * 8ULL);
                        }
                    }
                    set_engine_thread_readonly_pointer(*worker, child_thread->pthread_storage);
                }
                if (child_callbacks) fork_threads->run_fork_handlers(*worker, handlers, ForkPhase::child);
                const auto result = worker->run();
                if (!child->exec_process && !child->exit_status && !child->fault_signal && !engine_stop_requested(*worker))
                    child->exit_status = result.exit_code & 0xffU;
                stopped = engine_stop_requested(*worker);
            } catch (const ForkChildEnd&) {
            } catch (const ForkChildViolation& violation) {
                failure = violation.message;
            } catch (const std::exception& error) {
                failure = std::string("the child failed before exec: ") + error.what();
            } catch (...) {
                stopped = true;   // process stop (the engine unwinds the thread)
            }
            overlay = previous_overlay; fork_child = previous_child; guard = previous_guard;
            if (child_thread->pthread_storage) {
                set_engine_thread_readonly_pointer(*worker, 0);
                context.release_guest(child_thread->pthread_storage - 16);
                child_thread->pthread_storage = 0;
            }
            for (const auto& [module, address] : child_thread->tls_blocks) {
                if (parent_thread->tls_blocks.contains(module)) continue;
                try { context.release_guest(address); } catch (...) {}
            }
            context.release_thread(*worker);
        });
        host.join();
        {
            std::lock_guard lock(mutex);
            signal_masks.erase(child_identity);
            alternate_stacks.erase(child_identity);
        }
        worker.reset();
        m.write_bytes(s.sp, stack);
        for (const auto& [address, bytes] : saved) m.write_bytes(address, bytes);
        for (const auto address : child->allocations) { try { release(address); } catch (...) {} }
        if (stopped) throw ServiceError{89};
        if (!failure.empty() || (isolation_error && child->exit_status && !child->exec_attempted && !child->spawned_any)) {
            if (failure.empty()) failure = std::string("cannot isolate child exiting without exec: ") + isolation_error;
            std::cerr << "alchemy: fork emulation: " << failure << "; fork() fails with ENOSYS" << std::endl;
            throw ServiceError{enosys};
        }
        if (child->exec_process) {
            const auto& spawned = *child->exec_process;
            slot.publish(spawned, child->new_group ? spawned.pid : child->pgid,
                         child->new_session ? spawned.pid : child->sid, child->exec_program, true);
            if (fork_child) fork_child->spawned_any = true;
            return spawned.pid;
        }
        // A fault, signal, or child exit without a running process.
        if (discard_child_exit()) return child->pseudo_pid;
        Child pseudo; pseudo.pid = child->pseudo_pid; pseudo.pgid = child->pgid; pseudo.sid = child->sid;
        pseudo.pseudo_status = child->fault_signal ? child->fault_signal : (*child->exit_status & 0xff) << 8;
        slot.publish(std::move(pseudo));
        return child->pseudo_pid;
    };
    // Keep vfork on its synchronous path. Process fork resumes the caller's
    // continuation in a fresh FX process and never executes guest code on
    // the parent's behalf. A failed restore must not silently retry in-place.
    struct ForkRoute {
        bool worker;
        std::uint64_t expected_threads{1};
    };
    const auto fork = [this, worker_fork, base_request, current_environment]
            (transmute::CpuState& s, transmute::GuestMemory& m, ForkHandlers handlers, const PtyPair* pty,
             ForkRoute route) -> std::uint64_t {
        ChildSlot reservation(*this);
        if (route.worker) {
            // The synchronous parent cannot service a child's terminal read.
            if (pty) throw ServiceError{enotsup_error};
            return worker_fork(s, m, handlers, reservation);
        }
        if constexpr (!engine_can_stop<transmute::ReferenceEngine>) throw ServiceError{enosys};
        try {
            // Prepare handlers have finished. Pause live peers before
            // reading environment or descriptor state. Every early return
            // resumes them, including a failed snapshot.
            DarwinThreads::ForkPeers peers;
            const bool multiple = (!context.auto_process_fork || route.expected_threads > 1) &&
                                  context.thread_identities().size() > 1;
            if (multiple) {
                if (!fork_threads || pty) throw ProcessError(enotsup_error, "unsupported multithreaded fork request");
                peers = fork_threads->park_for_fork();
                if (!peers) throw ProcessError(peers.error(), peers.reason());
            }
            ForkSnapshot::check_process_state(*this, multiple, route.expected_threads);
            if (pty) check_fork_pty(*pty);
            auto request = base_request(current_environment());
            const auto images = context.images();
            if (context.executable.empty() || images.empty()) throw ProcessError(enotsup_error, "missing fork executable");
            request.target.host_program = context.executable;
            request.target.guest_program = guest_path_string(context.executable);
            request.target.argv = context.arguments;
            request.launch_options.push_back("--load-base");
            request.launch_options.push_back(std::to_string(images.front().header));
            auto table = snapshot_table<Impl, FdOverlay>(*this, request.cwd, request.umask);
            // Darwin kqueues and their aliases stay in the parent. Exclude
            // them from both the launch list and the saved descriptor flags.
            std::erase_if(table.slots, [](const auto& entry) { return entry.second.file->queue != nullptr; });
            std::set<int> inherited;
            for (const auto& [fd, slot] : table.slots) { static_cast<void>(slot); inherited.insert(fd); }
            request.fds = child_descriptors(table, &inherited);
            if (request.fds.size() != table.slots.size()) throw ProcessError(enotsup_error, "non-inheritable descriptor at fork");
            // A peer may close its descriptor immediately after release.
            // Keep the underlying open description alive through launch.
            std::vector<host::OwnedHandle> pinned;
            if (multiple) {
                pinned.reserve(request.fds.size());
                for (auto& fd : request.fds) {
                    if (fd.kind == ChildFdKind::socket)
                        throw ProcessError(enotsup_error, "socket at multithreaded fork");
                    if (fd.kind != ChildFdKind::handle) continue;
                    const auto copy = host::duplicate(host::Handle{static_cast<std::uintptr_t>(fd.handle)});
                    if (!copy) throw ProcessError(eagain_error, "could not retain descriptor at fork");
                    pinned.emplace_back(*copy);
                    fd.handle = copy->value;
                }
            }
            ForkSnapshot::Resources resources;
            request.fork_snapshot = ForkSnapshot::capture(*this, table, s, resources, handlers.size(), pty, peers);
            if (multiple && !peers.release()) throw ProcessError(peers.error(), peers.reason());
            const auto spawned = spawn_fork_child(request, resources.sections);
            reservation.publish(spawned, pty ? spawned.pid : request.pgid, pty ? spawned.pid : request.sid,
                                request.target.guest_program, true);
            return spawned.pid;
        } catch (const ProcessError& error) {
            std::cerr << "alchemy: process fork: " << error.what() << std::endl;
            throw ServiceError{error.error()};
        } catch (const std::bad_alloc&) {
            throw ServiceError{enomem};
        }
    };
    const auto fork_with_handlers = [this, fork](auto& s, auto& m, const PtyPair* pty) -> std::uint64_t {
        // Select once, before prepare handlers. A worker cannot isolate
        // writes to a shared mapping, run a child independently of a named
        // semaphore waiter, or give the child its own fresh interval timers.
        // Keep the worker for ordinary threaded fork/exec. Explicit auto
        // retains its strict single-thread contract even after a join.
        ForkRoute route{!process_fork || fork_child != nullptr};
        if (!route.worker && implicit_process_fork) {
            const auto seen = context.threads_seen();
            if (seen > 1) {
                route.worker = true;
                if (!pty && &context.calling_engine() == &context.main_engine()) {
                    std::lock_guard lock(mutex);
                    if (timer_helper || context.open_named_semaphores ||
                        std::ranges::any_of(mappings, [](const auto& entry) { return entry.second.section; }))
                        route = {false, seen};
                }
            }
        }
        if (!fork_threads) return fork(s, m, {}, pty, route);
        if (DarwinThreads::in_fork_handler()) throw ServiceError{enotsup_error};
        const auto handlers = fork_threads->fork_handlers();
        if (handlers.empty()) return fork(s, m, {}, pty, route);
        if (fork_child) throw ServiceError{enotsup_error};
        auto& engine = context.calling_engine();
        // A temporary worker cannot isolate the original main stack from
        // atfork handlers running in a different pthread's child.
        if (route.worker && implicit_process_fork && !pty && &engine != &context.main_engine())
            route = {false, context.threads_seen()};
        fork_threads->run_fork_handlers(engine, handlers, ForkPhase::prepare);
        std::uint64_t pid;
        try {
            pid = fork(s, m, handlers, pty, route);
        } catch (const ServiceError& failure) {
            context.set_errno(failure.value);
            fork_threads->run_fork_handlers(engine, handlers, ForkPhase::parent);
            throw;
        } catch (const std::bad_alloc&) {
            context.set_errno(enomem);
            fork_threads->run_fork_handlers(engine, handlers, ForkPhase::parent);
            throw;
        }
        fork_threads->run_fork_handlers(engine, handlers, ForkPhase::parent);
        return pid;
    };
    install("_fork", [fork_with_handlers](auto& s, auto& m) { return fork_with_handlers(s, m, nullptr); });
    install("_forkpty", [this, fork_with_handlers](auto& s, auto& m) {
        const auto result = s.x[0];
        validate(m, result, 4, true);
        const auto pair = open_pty(m, s.x[1], s.x[2], s.x[3]);
        try {
            const auto pid = fork_with_handlers(s, m, &pair);
            m.write32(result, static_cast<std::uint32_t>(pair.master));
            close_pty(pair, true);
            return pid;
        } catch (...) {
            close_pty(pair);
            throw;
        }
    });
    install("_vfork", [this, worker_fork](auto& s, auto& m) {
        ChildSlot reservation(*this);
        return worker_fork(s, m, {}, reservation);
    });
    // daemon(3) keeps running the program in a forked child, which fork
    // emulation cannot do (its child runs only up to exec or _exit).
    install("_daemon", [](auto&, auto&) -> std::uint64_t {
        std::cerr << "alchemy: daemon() needs a forked child that keeps running; it fails with ENOSYS" << std::endl;
        throw ServiceError{enosys};
    });

    // ---- posix_spawn ----
    install("_posix_spawn_file_actions_init", [this](auto& s, auto& m) -> std::uint64_t {
        validate(m, s.x[0], 8, true);
        const auto token = context.allocate_guest(16);
        { std::lock_guard lock(mutex); spawn_actions[token] = std::make_shared<SpawnFileActions>(); }
        m.write64(s.x[0], token); return 0;
    }, enomem);
    install("_posix_spawn_file_actions_destroy", [this](auto& s, auto& m) -> std::uint64_t {
        validate(m, s.x[0], 8, true);
        const auto token = m.read64(s.x[0]);
        { std::lock_guard lock(mutex); if (!spawn_actions.erase(token)) return einval; }
        context.release_guest(token); m.write64(s.x[0], 0); return 0;
    }, einval);
    const auto actions_of = [this](transmute::GuestMemory& m, std::uint64_t address) {
        validate(m, address, 8, false);
        std::lock_guard lock(mutex);
        const auto found = spawn_actions.find(m.read64(address));
        if (found == spawn_actions.end()) throw ServiceError{einval};
        return found->second;
    };
    // Error-number convention: these return the error instead of setting errno.
    const auto add_action = [this, actions_of](auto& s, auto& m, int kind) -> std::uint64_t {
        try {
            const auto actions = actions_of(m, s.x[0]);
            SpawnFileActions::Action action; action.kind = kind; action.fd = static_cast<std::int32_t>(s.x[1]);
            if (kind != 4 && (action.fd < 0 || action.fd >= 4096)) return ebadf;
            if (kind == 1) { action.target = static_cast<std::int32_t>(s.x[2]); if (action.target < 0 || action.target >= 4096) return ebadf; }
            if (kind == 2) { action.path = text(m, s.x[2]); action.flags = s.x[3]; action.mode = s.x[4]; }
            if (kind == 4) { action.path = text(m, s.x[1]); action.fd = -1; }
            std::lock_guard lock(mutex);
            actions->actions.push_back(std::move(action));
            return 0;
        } catch (const ServiceError& error) { return error.value; }
    };
    install("_posix_spawn_file_actions_addclose", [add_action](auto& s, auto& m) { return add_action(s, m, 0); });
    install("_posix_spawn_file_actions_adddup2", [add_action](auto& s, auto& m) { return add_action(s, m, 1); });
    install("_posix_spawn_file_actions_addopen", [add_action](auto& s, auto& m) { return add_action(s, m, 2); });
    install("_posix_spawn_file_actions_addinherit_np", [add_action](auto& s, auto& m) { return add_action(s, m, 3); });
    install("_posix_spawn_file_actions_addchdir_np", [add_action](auto& s, auto& m) { return add_action(s, m, 4); });
    install("_posix_spawn_file_actions_addfchdir_np", [add_action](auto& s, auto& m) { return add_action(s, m, 5); });

    install("_posix_spawnattr_init", [this](auto& s, auto& m) -> std::uint64_t {
        validate(m, s.x[0], 8, true);
        const auto token = context.allocate_guest(16);
        { std::lock_guard lock(mutex); spawn_attributes[token] = std::make_shared<SpawnAttributes>(); }
        m.write64(s.x[0], token); return 0;
    }, enomem);
    install("_posix_spawnattr_destroy", [this](auto& s, auto& m) -> std::uint64_t {
        validate(m, s.x[0], 8, true);
        const auto token = m.read64(s.x[0]);
        { std::lock_guard lock(mutex); if (!spawn_attributes.erase(token)) return einval; }
        context.release_guest(token); m.write64(s.x[0], 0); return 0;
    }, einval);
    const auto attributes_of = [this](transmute::GuestMemory& m, std::uint64_t address) {
        if (!address) throw ServiceError{einval};
        validate(m, address, 8, false);
        std::lock_guard lock(mutex);
        const auto found = spawn_attributes.find(m.read64(address));
        if (found == spawn_attributes.end()) throw ServiceError{einval};
        return found->second;
    };
    // posix_spawnattr_{set,get}{flags,pgroup,sigmask,sigdefault} and the Darwin extensions.
    const auto attribute = [this, attributes_of](const char* name, auto operation) {
        install(name, [this, attributes_of, operation](auto& s, auto& m) -> std::uint64_t {
            try {
                const auto attributes = attributes_of(m, s.x[0]);
                std::lock_guard lock(mutex);
                return operation(*attributes, s, m);
            }
            catch (const ServiceError& error) { return error.value; }
            catch (const std::bad_alloc&) { return enomem; }
        }, einval);
    };
    attribute("_posix_spawnattr_set_subsystem_root_path_np", [](SpawnAttributes& a, auto& s, auto& m) -> std::uint64_t {
        if (s.x[1]) a.subsystem_root_path = bounded_path(m, s.x[1]);
        else a.subsystem_root_path.reset();
        return 0;
    });
    attribute("_posix_spawnattr_setflags", [](SpawnAttributes& a, auto& s, auto&) -> std::uint64_t {
        constexpr std::uint32_t known = 0x1 | 0x2 | 0x4 | 0x8 | 0x40 | 0x80 | 0x100 | 0x400 | 0x4000;
        if (static_cast<std::uint16_t>(s.x[1]) & ~known) return einval;
        a.flags = static_cast<std::uint16_t>(s.x[1]); return 0; });
    attribute("_posix_spawnattr_getflags", [](SpawnAttributes& a, auto& s, auto& m) -> std::uint64_t {
        validate(m, s.x[1], 2, true); m.write8(s.x[1], static_cast<std::uint8_t>(a.flags)); m.write8(s.x[1] + 1, static_cast<std::uint8_t>(a.flags >> 8)); return 0; });
    attribute("_posix_spawnattr_setpgroup", [](SpawnAttributes& a, auto& s, auto&) -> std::uint64_t { a.pgroup = static_cast<std::uint32_t>(s.x[1]); return 0; });
    attribute("_posix_spawnattr_getpgroup", [](SpawnAttributes& a, auto& s, auto& m) -> std::uint64_t { validate(m, s.x[1], 4, true); m.write32(s.x[1], a.pgroup); return 0; });
    attribute("_posix_spawnattr_setsigmask", [](SpawnAttributes& a, auto& s, auto& m) -> std::uint64_t { validate(m, s.x[1], 4, false); a.sigmask = m.read32(s.x[1]); return 0; });
    attribute("_posix_spawnattr_getsigmask", [](SpawnAttributes& a, auto& s, auto& m) -> std::uint64_t { validate(m, s.x[1], 4, true); m.write32(s.x[1], a.sigmask); return 0; });
    attribute("_posix_spawnattr_setsigdefault", [](SpawnAttributes& a, auto& s, auto& m) -> std::uint64_t { validate(m, s.x[1], 4, false); a.sigdefault = m.read32(s.x[1]); return 0; });
    attribute("_posix_spawnattr_getsigdefault", [](SpawnAttributes& a, auto& s, auto& m) -> std::uint64_t { validate(m, s.x[1], 4, true); m.write32(s.x[1], a.sigdefault); return 0; });
    attribute("_posix_spawnattr_set_qos_class_np", [](SpawnAttributes& a, auto& s, auto&) -> std::uint64_t { a.qos = static_cast<std::uint32_t>(s.x[1]); return 0; });
    attribute("_posix_spawnattr_get_qos_class_np", [](SpawnAttributes& a, auto& s, auto& m) -> std::uint64_t { validate(m, s.x[1], 4, true); m.write32(s.x[1], a.qos); return 0; });
    // Binary preferences: an arm64 (or any) slice is what Alchemy runs.
    attribute("_posix_spawnattr_setbinpref_np", [](SpawnAttributes&, auto& s, auto& m) -> std::uint64_t {
        const auto count = s.x[1];
        for (std::uint64_t index = 0; index < count && index < 4; ++index) {
            const auto type = m.read32(s.x[2] + index * 4);
            if (type != 0x0100000cU && type != 0xffffffffU && type != 0) return enotsup_error;
        }
        if (s.x[3]) m.write64(s.x[3], count); return 0; });
    attribute("_posix_spawnattr_getbinpref_np", [](SpawnAttributes&, auto& s, auto& m) -> std::uint64_t {
        if (s.x[1]) m.write32(s.x[2], 0x0100000cU);
        if (s.x[3]) m.write64(s.x[3], s.x[1] ? 1 : 0); return 0; });
    // Architecture preferences (cpu type and subtype pairs): as the binary preferences, arm64
    // (any subtype) or "any" is what runs.
    attribute("_posix_spawnattr_setarchpref_np", [](SpawnAttributes&, auto& s, auto& m) -> std::uint64_t {
        const auto count = s.x[1];
        for (std::uint64_t index = 0; index < count && index < 4; ++index) {
            const auto type = m.read32(s.x[2] + index * 4);
            if (type != 0x0100000cU && type != 0xffffffffU && type != 0) return enotsup_error;
        }
        if (s.x[4]) m.write64(s.x[4], count); return 0; });
    attribute("_posix_spawnattr_getarchpref_np", [](SpawnAttributes&, auto& s, auto& m) -> std::uint64_t {
        if (s.x[1]) { if (s.x[2]) m.write32(s.x[2], 0x0100000cU); if (s.x[3]) m.write32(s.x[3], 0xffffffffU); }
        if (s.x[4]) m.write64(s.x[4], s.x[1] ? 1 : 0); return 0; });

    for (const auto searching : {false, true}) install(searching ? "_posix_spawnp" : "_posix_spawn",
        [this, searching, base_request, resolve, exec_in_place, start, actions_of, attributes_of, current_environment](auto& s, auto& m) -> std::uint64_t {
        try {
            SpawnFileActions actions; SpawnAttributes attributes;
            if (s.x[2]) { const auto value = actions_of(m, s.x[2]); std::lock_guard lock(mutex); actions = *value; }
            if (s.x[3]) { const auto value = attributes_of(m, s.x[3]); std::lock_guard lock(mutex); attributes = *value; }
            // SETEXEC replaces this process and has no separate child to resume.
            if ((attributes.flags & 0xc0) == 0xc0) return enotsup_error;
            if (s.x[0] && !(attributes.flags & 0x40)) validate(m, s.x[0], 4, true);
            auto envp = s.x[5] ? read_guest_strings(m, s.x[5]) : current_environment();
            auto path = text(m, s.x[1]);
            if (searching) {
                try { path = search_path(path, current_environment(), exec_environment()); }
                catch (const ProcessError& error) { return error.error(); }
            }
            std::optional<ChildSlot> reservation;
            if (!(attributes.flags & 0x40)) reservation.emplace(*this); // SETEXEC keeps the caller's slot
            auto request = base_request(envp);
            request.start_suspended = (attributes.flags & 0x80) != 0;
            if (attributes.subsystem_root_path) request.subsystem_root_path = *attributes.subsystem_root_path;
            // File actions run, in order, on a copy of the caller's table.
            FdOverlay table = snapshot_table<Impl, FdOverlay>(*this, request.cwd, request.umask);
            std::set<int> inherited;
            {
                struct Scope { FdOverlay*& slot; FdOverlay* previous; ~Scope() { slot = previous; } } scope{overlay, overlay};
                overlay = &table;
                for (const auto& action : actions.actions) {
                    switch (action.kind) {
                    case 0: static_cast<void>(close(action.fd)); inherited.erase(action.fd); break;
                    case 1:
                        if (action.fd == action.target) set_descriptor_cloexec(action.target, false);
                        else static_cast<void>(duplicate(action.fd, 0, action.target));
                        inherited.insert(action.target); break;
                    case 2: {
                        const auto opened = open_path(translate_path(action.path), action.flags, action.mode);
                        if (opened != action.fd) { static_cast<void>(duplicate(opened, 0, action.fd)); static_cast<void>(close(opened)); }
                        inherited.insert(action.fd); break;
                    }
                    case 3: set_descriptor_cloexec(action.fd, false); inherited.insert(action.fd); break;
                    case 4: {
                        const auto directory = translate_path(action.path);
                        std::error_code error;
                        if (!std::filesystem::is_directory(directory, error)) throw ServiceError{error ? host_error(error) : enotdir};
                        table.cwd = directory; break;
                    }
                    case 5: {
                        const auto record = file(action.fd);
                        if (!record->directory) throw ServiceError{enotdir};
                        table.cwd = record->path; break;
                    }
                    default: break;
                    }
                }
            }
            request.cwd = table.cwd;
            request.fds = child_descriptors(table, (attributes.flags & 0x4000) ? &inherited : nullptr);
            for (std::size_t signal = 1; signal < 32; ++signal)
                if ((attributes.flags & 0x4) && (attributes.sigdefault & (1U << (signal - 1)))) request.ignored_signals &= ~(1U << (signal - 1));
            if (attributes.flags & 0x8) request.signal_mask = attributes.sigmask;
            if (attributes.flags & 0x2) { if (attributes.pgroup) request.pgid = attributes.pgroup; else { request.new_group = true; request.pgid = 0; } }
            if (attributes.flags & 0x400) { request.new_session = request.new_group = true; request.pgid = 0; request.sid = 0; }
            request.target = resolve(path, read_guest_strings(m, s.x[4]), request.envp);
            if (attributes.flags & 0x40) return exec_in_place(std::move(request));   // POSIX_SPAWN_SETEXEC
            const auto attributes_token = s.x[3] ? m.read64(s.x[3]) : 0;
            // The special ports travel in the launch specification, written before the
            // child runs; spawn_started is the path when no provider serializes them.
            bool handed_over = false;
            if (context.spawn_special_ports)
                request.special_ports = [this, attributes_token, &handed_over](std::uint32_t pid) {
                    handed_over = true;
                    return context.spawn_special_ports(attributes_token, pid);
                };
            const auto spawned = start(request, path, &*reservation);
            if (context.spawn_started && !handed_over) context.spawn_started(attributes_token, spawned.pid);
            if (s.x[0]) { validate(m, s.x[0], 4, true); m.write32(s.x[0], spawned.pid); }
            return 0;
        } catch (const ServiceError& error) { return error.value; }
    }, einval);

    // ---- wait ----
    // Selects a child: pid > 0 that pid, -1 any, 0 this group, < -1 group -pid.
    // Use waitid's event bits internally. Reading a job change never reaps
    // the child, closes its process handle or accounts for its CPU time.
    const auto wait_child = [this, discard_child_exit](std::int64_t selector, std::uint64_t options) -> std::pair<std::uint32_t, std::uint32_t> {
        const bool consume = !(options & 0x20), stops = (options & 8) != 0, continues = (options & 16) != 0;
        const auto matches = [&](const Child& child) {
            if (!child.waitable) return false;
            if (selector > 0) return child.pid == static_cast<std::uint32_t>(selector);
            if (selector == -1) return true;
            const auto group = selector == 0 ? (fork_child ? fork_child->pgid : own_pgid) : static_cast<std::uint32_t>(-selector);
            return child.pgid == group;
        };
        for (;;) {
            if (child_signal_checkpoint()) throw ServiceError{eintr_error};
            std::vector<host::Handle> pending;
            const bool discard = discard_child_exit();
            bool any = false;
            std::optional<std::pair<std::uint32_t, std::uint32_t>> finished;
            {
                std::lock_guard lock(children_mutex);
                for (auto it = children.begin(); it != children.end();) {
                    const auto current = it++;
                    auto& child = current->second;
                    if (!matches(child)) continue;
                    std::optional<std::uint32_t> status = child.pseudo_status;
                    bool ended = !child.process;
                    if (!status) if (const auto code = ended_child(child.process)) { status = darwin_wait_status(*code); ended = true; }
                    // A child this process ended with SIGKILL (see signal_child) is
                    // reported at once with the signal its exit code carries,
                    // WIFSIGNALED / WTERMSIG = killed_by; wait4's rusage is the
                    // CPU time it used. Alchemy delivers no SIGCHLD, so
                    // nothing else can report the child a second time.
                    if (!status && child.kill_certain) status = child.killed_by & 0x7f;
                    if (!status) {
                        any = true;
                        if (child.process) {
                            if (stops || continues) {
                                const auto signal = process_tree::child_change(child.pid, process_id(), stops, continues, consume);
                                if (signal) { finished.emplace(child.pid, (signal << 8) | 127U); break; }
                            }
                            pending.push_back(child_process(child.process));
                        }
                        continue;
                    }
                    if (!discard && !(options & 4)) continue;
                    const std::pair<std::uint32_t, std::uint32_t> result{child.pid, *status};
                    if (consume || discard) {
                        if (child.process && ended) {
                            if (const auto used = host::process::usage(child.pid)) {
                                reaped_user_ns += used->user_ns;
                                reaped_system_ns += used->system_ns;
                                const auto thread = context.current_thread();
                                last_reaped[thread ? thread->identity : 0] = {child.pid, used->user_ns, used->system_ns};
                            }
                            host::close(child_process(child.process));
                        }
                        else if (child.process) retire_child_process(child.process, child.pid);
                        children.erase(current);
                    }
                    // SIG_IGN and SA_NOCLDWAIT still allow waiting for stops,
                    // but an exited child cannot supply a zombie status.
                    if (discard) continue;
                    finished = result;
                    break;
                }
            }
            // A shell may have posted a signal just before exiting. Run
            // ordinary guest signal handling before returning from wait or
            // pclose, never with the child table or a stream locked.
            if (!fork_child && deliver_self_signal) {
                auto bits = process_tree::take_child_signals();
                if (bits) {
                    while (bits) {
                        deliver_self_signal(static_cast<std::uint64_t>(std::countr_zero(bits)) + 1);
                        bits &= bits - 1;
                    }
                    // A handler could itself have waited and closed a handle.
                    if (!finished) continue;
                }
            }
            if (finished) return *finished;
            if (!any) throw ServiceError{echild};
            if (options & 1) return {0, 0};   // WNOHANG
            if (process_exiting(context)) throw ServiceError{eintr_error};
            if (pending.size() > host::sync::max_wait_handles) pending.resize(host::sync::max_wait_handles);
            if (pending.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            else static_cast<void>(host::sync::wait_any(pending, (stops || continues) ? 5'000'000 : 50'000'000));
        }
    };
    const auto wait_common = [this, wait_child](auto& s, auto& m, std::int64_t selector, std::uint64_t status_address,
                                          std::uint64_t options, std::uint64_t usage) -> std::uint64_t {
        if (options & ~(1ULL | 2ULL | 0x10ULL)) throw ServiceError{einval};   // WNOHANG, WUNTRACED, WCONTINUED
        if (status_address) validate(m, status_address, 4, true);
        if (usage) validate(m, usage, 144, true);
        static_cast<void>(s);
        const auto [pid, status] = wait_child(selector, 4 | (options & 0x11) | ((options & 2) ? 8 : 0));
        if (pid && status_address) m.write32(status_address, status);
        if (pid && usage) {
            // struct rusage: ru_utime @0 and ru_stime @16 (struct timeval); the rest stays 0.
            m.fill_bytes(usage, 0, 144);
            ReapedUsage used;
            {
                std::lock_guard lock(children_mutex);
                const auto thread = context.current_thread();
                if (const auto found = last_reaped.find(thread ? thread->identity : 0); found != last_reaped.end() && found->second.pid == pid)
                    used = found->second;
            }
            for (const auto& [offset, nanoseconds] : std::array<std::pair<std::uint64_t, std::uint64_t>, 2>{{{0, used.user_ns}, {16, used.system_ns}}}) {
                m.write64(usage + offset, nanoseconds / 1'000'000'000);
                m.write32(usage + offset + 8, static_cast<std::uint32_t>((nanoseconds % 1'000'000'000) / 1000));
            }
        }
        return pid;
    };
    install("_waitpid", [wait_common](auto& s, auto& m) { return wait_common(s, m, static_cast<std::int32_t>(s.x[0]), s.x[1], s.x[2], 0); });
    install("_wait4", [wait_common](auto& s, auto& m) { return wait_common(s, m, static_cast<std::int32_t>(s.x[0]), s.x[1], s.x[2], s.x[3]); });
    install("_wait", [wait_common](auto& s, auto& m) { return wait_common(s, m, -1, s.x[0], 0, 0); });
    install("_wait3", [wait_common](auto& s, auto& m) { return wait_common(s, m, -1, s.x[0], s.x[1], s.x[2]); });
    for (const auto alias : {"_waitpid$NOCANCEL", "_wait4$NOCANCEL", "_wait$NOCANCEL", "_wait3$NOCANCEL"})
        context.install_export(std::string(system_library), alias,
            *context.resolve(system_library, std::string_view(alias).substr(0, std::string_view(alias).find('$'))));
    // int waitid(idtype_t, id_t, siginfo_t*, int): P_ALL 0, P_PID 1, P_PGID 2;
    // WEXITED 4, WSTOPPED 8, WCONTINUED 16, WNOHANG 1, WNOWAIT 0x20.
    install("_waitid", [wait_child](auto& s, auto& m) -> std::uint64_t {
        const std::uint64_t type = s.x[0], options = s.x[3];
        const auto id = static_cast<std::uint32_t>(s.x[1]);
        if (type > 2 || !(options & 0x1c) || (options & ~0x3dULL)) throw ServiceError{einval};
        const std::int64_t selector = type == 0 ? -1 : type == 1 ? static_cast<std::int64_t>(id) : -static_cast<std::int64_t>(id);
        if (type == 2 && id <= 1) throw ServiceError{einval};
        if (s.x[2]) validate(m, s.x[2], 104, true);
        const auto [pid, status] = wait_child(selector, options);
        if (s.x[2]) {
            m.fill_bytes(s.x[2], 0, 104);
            if (pid) {
                const bool job_change = (status & 0x7f) == 127;
                const bool signaled = !job_change && (status & 0x7f) != 0;
                const auto detail = signaled ? (status & 0x7f) : ((status >> 8) & 0xff);
                m.write32(s.x[2], 20);                              // si_signo SIGCHLD
                m.write32(s.x[2] + 8, job_change ? (detail == 19 ? 6U : 5U) : (signaled ? 2U : 1U));
                m.write32(s.x[2] + 12, pid); m.write32(s.x[2] + 16, 1000);
                m.write32(s.x[2] + 20, detail);
            }
        }
        return 0;
    });

    // ---- signals to processes ----
    // A signal delivered on the calling thread: SIG_IGN and ignored-by-default signals do nothing, a handler runs
    // now, the default action of a terminating signal ends the process.
    // A handler with SA_ONSTACK runs on the thread's alternate stack (sigaltstack) when one is set and no handler runs
    // on it already: through this trampoline, which switches sp around the call. x0..x2: the handler's arguments,
    // x3: the handler, x4: the top of the alternate stack.
    constexpr std::array<std::uint32_t, 7> on_stack_code{
        0x910003e9U,   // mov x9, sp
        0x9100009fU,   // mov sp, x4
        0xa9bf7be9U,   // stp x9, x30, [sp, #-16]!
        0xd63f0060U,   // blr x3
        0xa8c17be9U,   // ldp x9, x30, [sp], #16
        0x9100013fU,   // mov sp, x9
        0xd65f03c0U};  // ret
    const auto on_stack = context.allocate_guest(on_stack_code.size() * 4);
    for (std::size_t index = 0; index < on_stack_code.size(); ++index) context.calling_engine().write32(on_stack + index * 4, on_stack_code[index]);
    context.calling_engine().set_memory_access(on_stack, true, false, true);
    // Only a caught signal interrupts a wait. Neither an ignored signal
    // nor a default stop followed by a resume has run a guest handler.
    const auto run_action = [this, on_stack](std::uint64_t signal, bool from_parent) -> bool {
        if (!signal) return false;
        SignalAction action;
        { std::lock_guard lock(mutex); action = signal_table()[static_cast<std::size_t>(signal)]; }
        if (action.handler == 1 && signal != 9 && signal != 17) return false;
        if (action.handler > 1 && signal != 9 && signal != 17) {
            const auto identity = context.current_thread()->identity;
            std::optional<std::uint64_t> stack_top;
            AlternateStack alternate;
            std::uint32_t previous_mask;
            {
                std::lock_guard lock(mutex);
                if (action.flags & 4) signal_table()[static_cast<std::size_t>(signal)] = SignalAction{}; // SA_RESETHAND
                auto& mask = signal_masks[identity];
                previous_mask = mask;
                const auto self = (action.flags & 0x10U) ? 0U : (1U << (signal - 1)); // SA_NODEFER
                mask = (mask | action.mask | self) & ~((1U << 8) | (1U << 16)); // never block KILL/STOP
                publish_signal_masks();
                if (const auto found = alternate_stacks.find(identity); found != alternate_stacks.end()) {
                    alternate = found->second;
                    alternate.active = signal_frame::on_alternate_stack(alternate, context.calling_engine().state().sp);
                    if ((action.flags & 1) && !alternate.disabled && !alternate.active) {
                        stack_top = (alternate.base + alternate.size) & ~15ULL;
                        found->second.active = true;
                    }
                }
            }
            const auto invoke_handler = [&](std::uint64_t info, std::uint64_t context_argument) {
                if (stack_top) {
                    const std::array<std::uint64_t, 5> arguments{signal, info, context_argument, action.handler, *stack_top};
                    static_cast<void>(EngineAdapter(context.calling_engine()).call(on_stack, arguments));
                } else {
                    const std::array<std::uint64_t, 3> arguments{signal, info, context_argument};
                    static_cast<void>(EngineAdapter(context.calling_engine()).call(action.handler, arguments));
                }
            };
            const auto leave_handler = [&] {
                std::lock_guard lock(mutex);
                signal_masks[identity] = previous_mask;
                publish_signal_masks();
                if (stack_top) alternate_stacks[identity].active = false;
            };
            try {
                if (action.flags & 0x40) {   // SA_SIGINFO: (signal, siginfo_t*, ucontext*)
                    // Capture the receiving thread before the nested callback
                    // replaces its argument registers and switches stacks.
                    const auto frame = context.allocate_guest(signal_frame::kFrame);
                    try {
                        auto& engine = context.calling_engine();
                        const auto info = frame + signal_frame::kUcontext + signal_frame::kMcontext;
                        signal_frame::write(engine, frame, engine.state(), previous_mask, alternate, alternate.active);
                        engine.write32(info, static_cast<std::uint32_t>(signal));
                        engine.write32(info + 12, from_parent ? own_ppid : process_id()); engine.write32(info + 16, 1000);
                        invoke_handler(info, frame);
                    } catch (...) { context.release_guest(frame); throw; }
                    context.release_guest(frame);
                } else invoke_handler(0, 0);
            } catch (...) { leave_handler(); throw; }
            leave_handler();
            if (fork_child) return true;
            {
                std::lock_guard lock(mutex);
                ++handled_signals;
                last_handled_signal = static_cast<std::uint32_t>(signal);
            }
            signal_handled.notify_all();
            return true;
        }
        if (signal_ignored_by_default(signal)) return false;
        if (signal_stops_by_default(signal)) {
            if (!fork_child && context.child_launch && process_tree::stop_self(static_cast<std::uint32_t>(signal))) return false;
            std::cerr << "alchemy: a job-control stop needs a separate Alchemy child process" << std::endl;
            throw ServiceError{enotsup_error};
        }
        const auto reason = "Darwin signal " + std::to_string(signal) +
            (from_parent ? " sent by the parent (default action)" : " sent to the process itself (default action)");
        fatal_signal(static_cast<std::uint32_t>(signal), reason);
    };
    const auto signal_child = [this](Child& child, std::uint64_t signal) -> std::uint64_t {
        if (!signal || child.pseudo_status) return 0;
        if (child.killed_by) {
            if (signal == 9) child.kill_certain = true;
            return 0;
        }
        if (!child.process || ended_child(child.process)) return 0;
        if (signal != 9 && process_tree::signal_child(child.pid, process_id(), static_cast<std::uint32_t>(signal))) return 0;
        if (signal_ignored_by_default(signal)) return 0;
        // A just-spawned child may not have published its record yet.
        if (signal_stops_by_default(signal)) throw ServiceError{eagain_error};
        // SIGKILL and uncaught, unblocked fatal signals still terminate a
        // child even in a tight guest loop. Only SIGKILL permits reporting
        // the wait status before host teardown is complete.
        if (host::process::terminate(child_process(child.process), child_signal_exit_marker | static_cast<std::uint32_t>(signal)))
            child.killed_by = static_cast<std::uint32_t>(signal);
        if (child.killed_by && signal == 9) child.kill_certain = true;
        return 0;
    };
    // Generation (sigprocmask(2), sigwait(2)): a signal for the calling thread (raise), for another thread of this
    // process (pthread_kill, `other_thread`) or for the process (kill, the interval timer: `process_wide`) stays
    // pending while it is blocked: in the thread it is for, or for the process in `mask_owner` (the calling thread,
    // or the thread that armed the timer). SIG_IGN discards it. Not blocked, it is delivered now on the calling
    // thread; a signal for another thread waits until that thread unblocks it, waits for signals (sigsuspend,
    // pause, sigwait), sleeps or changes its mask. SIGKILL and SIGSTOP cannot be blocked.
    // A fork worker does not notify the parent's dispatch signal sources.
    const auto generate = [this, run_action](std::uint64_t signal, bool process_wide, std::optional<std::uint64_t> other_thread,
                                             std::optional<std::uint64_t> mask_owner) -> std::uint64_t {
        if (!signal) return 0;
        if (!fork_child && context.signal_observed) context.signal_observed(static_cast<int>(signal));
        const auto bit = 1U << (signal - 1);
        const auto identity = context.current_thread()->identity;
        {
            std::lock_guard lock(mutex);
            if (signal_table()[static_cast<std::size_t>(signal)].handler == 1 && signal != 9 && signal != 17) return 0;
            if (other_thread && *other_thread != identity) {
                thread_pending[*other_thread] |= bit;
                signal_handled.notify_all();
                return 0;
            }
            const auto owner = mask_owner.value_or(identity);
            const bool blocked = signal != 9 && signal != 17 && (signal_masks[owner] & bit);
            if (blocked) {
                if (fork_child) { fork_child->pending |= bit; return 0; }
                if (process_wide) process_pending |= bit;
                else thread_pending[identity] |= bit;
                signal_handled.notify_all();
                return 0;
            }
        }
        static_cast<void>(run_action(signal, false));
        // A handler may have raised a temporarily blocked signal. Drain it
        // iteratively with the restored mask, including further re-raises.
        std::uint32_t mask;
        { std::lock_guard lock(mutex); mask = signal_masks[identity]; }
        if (!context.requested_exit()) static_cast<void>(deliver_pending_signals(mask));
        return 0;
    };
    // Runs the pending signals `mask` does not block on the calling thread, its own first, lowest number first.
    const auto deliver_pending = [this, run_action](std::uint32_t mask) -> bool {
        const auto identity = context.current_thread()->identity;
        bool delivered = false;
        for (;;) {
            std::uint64_t signal = 0;
            bool from_parent = false;
            {
                std::lock_guard lock(mutex);
                const auto ready = pending_for_thread(identity) & ~mask;
                if (!ready) return delivered;
                const auto bit = ready & (~ready + 1);
                if (!take_pending_signal(identity, bit, from_parent)) continue;
                signal = static_cast<std::uint64_t>(std::countr_zero(bit)) + 1;
            }
            if (from_parent && context.signal_observed) context.signal_observed(static_cast<int>(signal));
            if (run_action(signal, from_parent)) delivered = true;
            if (context.requested_exit()) return true;
        }
    };
    deliver_pending_signals = deliver_pending;
    const auto deliver_self = [generate](std::uint64_t signal) -> std::uint64_t { return generate(signal, true, std::nullopt, std::nullopt); };
    deliver_self_signal = [deliver_self](std::uint64_t signal) {
        try { static_cast<void>(deliver_self(signal)); } catch (const ServiceError&) {}
    };
    const auto kill = [this, deliver_self, signal_child](std::int64_t pid, std::uint64_t signal) -> std::uint64_t {
        if (signal > 31) throw ServiceError{einval};
        if (pid > 0 && static_cast<std::uint32_t>(pid) == process_id()) return deliver_self(signal);
        if (fork_child && signal) throw ServiceError{enotsup_error};
        if (pid > 0) {
            {
                std::lock_guard lock(children_mutex);
                const auto found = children.find(static_cast<std::uint32_t>(pid));
                if (found != children.end()) return signal_child(found->second, signal);
            }
            // A child already reaped while the host still ends its process.
            {
                std::lock_guard lock(ending_children->mutex);
                if (ending_children->pids.contains(static_cast<std::uint32_t>(pid))) throw ServiceError{esrch_error};
            }
            // Another process of the Alchemy tree (process_tree.hpp): it cannot
            // run a handler for a signal from outside, so a signal whose default
            // action ends a process ends it (its image after exec in place too).
            if (const auto record = process_tree::lookup(static_cast<std::uint32_t>(pid))) {
                if (!signal || signal_ignored_by_default(signal)) return 0;
                if (signal_stops_by_default(signal)) {
                    std::cerr << "alchemy: stopping another process (signal " << signal << ") is unsupported" << std::endl;
                    throw ServiceError{enotsup_error};
                }
                bool ended = false;
                for (const auto host_pid : {record->host_pid, record->pid}) {
                    ended = host::process::terminate_pid(host_pid, child_signal_exit_marker | static_cast<std::uint32_t>(signal)) || ended;
                    if (host_pid == record->pid) break;
                }
                if (!ended) throw ServiceError{eperm_error};
                return 0;
            }
            // Another host process: existence check only.
            const auto running = host::process::is_running(static_cast<std::uint32_t>(pid));
            if (!running) throw ServiceError{running.error() == host::Error::access_denied ? eperm_error : esrch_error};
            if (!*running) throw ServiceError{esrch_error};
            if (signal) throw ServiceError{eperm_error};
            return 0;
        }
        // Process groups: 0 the caller's, -1 every child, < -1 group -pid.
        const auto group = pid == 0 ? own_pgid : static_cast<std::uint32_t>(-pid);
        bool any = false;
        {
            std::lock_guard lock(children_mutex);
            for (auto& [identity, child] : children) {
                static_cast<void>(identity);
                if (child.pseudo_status || !child.waitable) continue;
                if (pid != -1 && child.pgid != group) continue;
                any = true;
                static_cast<void>(signal_child(child, signal));
            }
        }
        if (pid != -1 && group == own_pgid && !fork_child) return deliver_self(signal);
        if (!any) throw ServiceError{esrch_error};
        return 0;
    };
    install("_kill", [kill](auto& s, auto&) { return kill(static_cast<std::int32_t>(s.x[0]), s.x[1]); });
    install("_killpg", [kill](auto& s, auto&) {
        if (static_cast<std::int32_t>(s.x[0]) <= 1) throw ServiceError{einval};
        return kill(-static_cast<std::int64_t>(static_cast<std::int32_t>(s.x[0])), s.x[1]);
    });
    install("_raise", [generate](auto& s, auto&) {
        if (s.x[0] == 0 || s.x[0] > 31) throw ServiceError{einval};
        return generate(s.x[0], false, std::nullopt, std::nullopt);
    });
    // sigsuspend(mask) / pause() / sigpause(signal): the thread's mask becomes `mask` (pause
    // keeps it; sigpause unblocks `signal`) until a signal outside it is delivered, then the old
    // mask is back and the call fails with EINTR. Check parent requests periodically since
    // a separate process cannot wake the in-process condition variable.
    // A pending signal the mask unblocks is delivered on this thread at once (and one that becomes pending later
    // wakes it); a handler run on another thread for a signal outside the mask wakes it too.
    const auto suspend = [this, deliver_pending](std::optional<std::uint32_t> mask) -> std::uint64_t {
        const auto identity = context.current_thread()->identity;
        std::uint32_t previous, waiting;
        {
            std::lock_guard lock(mutex);
            auto& current = signal_masks[identity];
            previous = current;
            waiting = mask ? *mask & ~((1U << 8) | (1U << 16)) : previous;
            current = waiting;
            publish_signal_masks();
        }
        const auto restore = [this, identity, previous] {
            std::lock_guard lock(mutex);
            signal_masks[identity] = previous;
            publish_signal_masks();
        };
        try {
            for (;;) {
                if (context.child_launch && !fork_child) process_tree::child_checkpoint();
                if (deliver_pending(waiting)) break;
                std::unique_lock lock(mutex);
                const auto seen = handled_signals;
                bool woke = false;
                while (!(pending_for_thread(identity) & ~waiting)) {
                    if (handled_signals != seen && last_handled_signal && !(waiting & (1U << (last_handled_signal - 1)))) { woke = true; break; }
                    if (context.requested_exit()) { woke = true; break; }
                    signal_handled.wait_for(lock, std::chrono::milliseconds(50));
                    if (context.child_launch && !fork_child) {
                        lock.unlock();
                        process_tree::child_checkpoint();
                        lock.lock();
                    }
                }
                if (woke) break;
            }
        } catch (...) { restore(); throw; }
        restore();
        throw ServiceError{eintr_error};
    };
    // int sigaltstack(const stack_t* ss, stack_t* oss): stack_t {ss_sp @0, ss_size @8, ss_flags @16}. The old stack
    // is copied out first. Darwin still accepts 8 KiB stacks for older
    // clients even though the current SDK advertises a larger MINSIGSTKSZ.
    install("_sigaltstack", [this](auto& s, auto& m) -> std::uint64_t {
        const auto identity = context.current_thread()->identity;
        if (s.x[1]) validate(m, s.x[1], 24, true);
        std::lock_guard lock(mutex);
        auto& current = alternate_stacks[identity];
        const bool active = signal_frame::on_alternate_stack(current, s.sp);
        if (s.x[1]) {
            m.write64(s.x[1], current.base); m.write64(s.x[1] + 8, current.size);
            m.write32(s.x[1] + 16, (active ? 1U : 0U) | (current.disabled ? 4U : 0U));
            m.write32(s.x[1] + 20, 0);
        }
        if (!s.x[0]) return 0;
        validate(m, s.x[0], 24, false);
        const auto flags = m.read32(s.x[0] + 16);
        if (flags & ~4U) throw ServiceError{einval};
        if (flags & 4) {
            if (active) throw ServiceError{einval};
            // SS_DISABLE ignores the supplied address and size. Subsequent
            // queries still return the previous stack's bounds.
            current.disabled = true;
            return 0;
        }
        if (active) throw ServiceError{eperm};
        const auto size = m.read64(s.x[0] + 8);
        // Apple's UNIX03 sigaltstack wrapper enforces MINSIGSTKSZ (32 KiB)
        // on Darwin even though the legacy kernel syscall accepted 8 KiB.
        if (size < 32768) throw ServiceError{enomem};
        current = AlternateStack{m.read64(s.x[0]), size, false, false};
        return 0;
    });
    // int sigwait(const sigset_t* set, int* sig): takes a pending signal of `set` (the thread's own first) without
    // running its handler, waiting until one is generated; the error number is the result (EINVAL for an empty set).
    install("_sigwait", [this](auto& s, auto& m) -> std::uint64_t {
        validate(m, s.x[0], 4, false);
        validate(m, s.x[1], 4, true);
        const auto set = m.read32(s.x[0]) & ~((1U << 8) | (1U << 16));
        if (!set) return einval;
        const auto identity = context.current_thread()->identity;
        std::unique_lock lock(mutex);
        for (;;) {
            if (const auto ready = pending_for_thread(identity) & set) {
                const auto bit = ready & (~ready + 1);
                bool from_parent = false;
                if (!take_pending_signal(identity, bit, from_parent)) continue;
                m.write32(s.x[1], static_cast<std::uint32_t>(std::countr_zero(bit)) + 1);
                return 0;
            }
            if (context.requested_exit()) return eintr_error;
            signal_handled.wait_for(lock, std::chrono::milliseconds(50));
            if (context.child_launch && !fork_child) {
                lock.unlock();
                process_tree::child_checkpoint();
                lock.lock();
            }
        }
    });
    // Hidden entries for the thread layer (process/threads.cpp): pthread_kill of another thread, and a new thread's
    // signal mask (its creator's) and empty pending set.
    install("___alchemy_signal_thread", [generate](auto& s, auto&) -> std::uint64_t {
        return generate(s.x[1], false, s.x[0], std::nullopt);
    });
    install("___alchemy_signal_inherit", [this](auto& s, auto&) -> std::uint64_t {
        const auto identity = context.current_thread()->identity;
        std::lock_guard lock(mutex);
        const auto mask = signal_masks[identity];
        signal_masks[s.x[0]] = mask;
        thread_pending[s.x[0]] = 0;
        return 0;
    });
    for (const auto name : {"_sigsuspend", "_sigsuspend$NOCANCEL"})
        install(name, [suspend](auto& s, auto& m) -> std::uint64_t {
            validate(m, s.x[0], 4, false);
            return suspend(m.read32(s.x[0]));
        });
    install("_pause", [suspend](auto&, auto&) -> std::uint64_t { return suspend(std::nullopt); });
    install("_sigpause", [this, suspend](auto& s, auto&) -> std::uint64_t {
        if (s.x[0] == 0 || s.x[0] > 31) throw ServiceError{einval};
        std::uint32_t mask;
        { std::lock_guard lock(mutex); mask = signal_masks[context.current_thread()->identity]; }
        return suspend(mask & ~(1U << (s.x[0] - 1)));
    });

    // alarm and ualarm share ITIMER_REAL. The other clocks charge process
    // user time and process user + kernel time respectively. A single guest
    // helper delivers process-directed signals outside the services lock.
    using microseconds = std::chrono::microseconds;
    using Clocks = std::array<microseconds, 3>;
    const auto sample = [](bool cpu) -> std::optional<Clocks> {
        Clocks clocks{};
        clocks[0] = std::chrono::duration_cast<microseconds>(std::chrono::steady_clock::now().time_since_epoch());
        if (cpu) {
            const auto used = host::process::cpu_usage();
            if (!used) return std::nullopt;
            clocks[1] = microseconds{static_cast<std::int64_t>(used->user_ns / 1000)};
            clocks[2] = clocks[1] + microseconds{static_cast<std::int64_t>(used->system_ns / 1000)};
        }
        return clocks;
    };
    const bool parkable_timer = process_fork && (!context.auto_process_fork || implicit_process_fork);
    const auto timer_step = context.install_function("___alchemy_itimer_thread", [this, generate, sample, parkable_timer](transmute::CpuState& s, transmute::GuestMemory&) {
        constexpr std::array<unsigned, 3> signals{14, 26, 27}; // ALRM, VTALRM, PROF
        while (!context.requested_exit()) {
            std::array<std::uint64_t, 3> owners{};
            {
                std::unique_lock lock(mutex);
                const bool cpu = interval_timers[1].due.count() || interval_timers[2].due.count();
                const auto clocks = sample(cpu);
                microseconds wait{50'000};
                bool expired = false;
                for (std::size_t i = 0; clocks && i < interval_timers.size(); ++i) {
                    auto& timer = interval_timers[i];
                    if (!timer.due.count()) continue;
                    const auto left = timer.due - (*clocks)[i];
                    if (left.count() > 0) {
                        // CPU time can advance on several cores, or stop
                        // during a sleep. Sample it only while armed.
                        wait = std::min(wait, i ? std::clamp(left, microseconds{1'000}, microseconds{10'000}) : left);
                        continue;
                    }
                    expired = true;
                    owners[i] = timer.owner;
                    // Coalesce missed periods and preserve the original phase.
                    if (timer.period.count()) timer.due += timer.period * (1 + (-left) / timer.period);
                    else timer.due = {};
                }
                if (!expired) timer_changed.wait_for(lock, wait);
            }
            for (std::size_t i = 0; i < owners.size() && !context.requested_exit(); ++i)
                if (owners[i]) static_cast<void>(generate(signals[i], true, std::nullopt, owners[i]));
            // Return to a parkable guest backedge even when disarmed.
            if (parkable_timer) { s.x[0] = context.requested_exit() ? 0 : 1; return; }
        }
        s.x[0] = 0;
    });
    // Install this with the other providers in both parent and child. An
    // allocation made only on the first alarm would shift later guest pointers.
    // No services lock or in-flight signal delivery crosses the backedge.
    constexpr std::array<std::uint32_t, 6> timer_code{
        0xa9bf7bfdU,   // stp x29, x30, [sp, #-16]!
        0x580000b0U,   // loop: ldr x16, literal at +24
        0xd63f0200U,   // blr x16
        0xb5ffffc0U,   // cbnz x0, loop
        0xa8c17bfdU,   // ldp x29, x30, [sp], #16
        0xd65f03c0U};  // ret
    const auto timer_loop = context.allocate_guest(32);
    for (std::size_t index = 0; index < timer_code.size(); ++index)
        context.calling_engine().write32(timer_loop + index * 4, timer_code[index]);
    context.calling_engine().write64(timer_loop + 24, timer_step);
    context.calling_engine().set_memory_access(timer_loop, true, false, true);
    const auto timer_thread = parkable_timer ? timer_loop : timer_step;
    using TimerValue = std::pair<microseconds, microseconds>; // time left, period
    const auto timer_state = [](const IntervalTimer& timer, microseconds now) -> TimerValue {
        return {std::max(microseconds{}, timer.due - now), timer.period};
    };
    const auto interval = [this, timer_thread, timer_state, sample, parkable_timer](std::uint64_t which,
        std::optional<TimerValue> replacement) -> TimerValue {
        if (which >= interval_timers.size()) throw ServiceError{einval};
        // The pre-exec worker shares the parent's address space, but fork
        // never inherits the parent's interval timers.
        if (fork_child) return {};
        TimerValue previous;
        bool start = false;
        {
            std::lock_guard lock(mutex);
            auto& timer = interval_timers[which];
            const auto clocks = sample(which != 0);
            if (!clocks) throw ServiceError{enosys};
            const auto now = (*clocks)[which];
            previous = timer_state(timer, now);
            if (!replacement) return previous;
            const auto [value, period] = *replacement;
            timer = {value.count() ? now + value : microseconds{}, period, context.current_thread()->identity};
            start = value.count() && !timer_started;
            if (start) timer_started = true;
        }
        timer_changed.notify_all();
        if (start) {
            const auto create = context.resolve(system_library, "_pthread_create");
            const auto detach = context.resolve(system_library, "_pthread_detach");
            const auto cell = context.allocate_guest(8);
            const std::array<std::uint64_t, 4> arguments{cell, 0, timer_thread, 0};
            const auto failed = !create || EngineAdapter(context.calling_engine()).call(create->address, arguments) != 0;
            if (!failed) {
                const std::array<std::uint64_t, 1> thread{context.calling_engine().read64(cell)};
                // Record the actual helper before returning from alarm so both
                // process-fork parking and worker-fork snapshots can identify it.
                if (const auto identify = context.resolve(system_library, "_pthread_threadid_np")) {
                    const std::array<std::uint64_t, 2> lookup{thread[0], cell};
                    if (!EngineAdapter(context.calling_engine()).call(identify->address, lookup)) {
                        const auto identity = context.calling_engine().read64(cell);
                        std::lock_guard lock(mutex);
                        // Fork parking uses the scheduler's local identity.
                        timer_helper = static_cast<std::uint32_t>(identity);
                    }
                }
                if (detach) static_cast<void>(EngineAdapter(context.calling_engine()).call(detach->address, thread));
            }
            context.release_guest(cell);
            if (failed) {
                std::lock_guard lock(mutex);
                timer_started = false;
                interval_timers = {};
                throw ServiceError{eagain_error};
            }
        }
        return previous;
    };
    // struct itimerval {struct timeval it_interval, it_value}; timeval {time_t tv_sec; suseconds_t tv_usec} (16 bytes).
    const auto read_timeval = [](transmute::GuestMemory& m, std::uint64_t address) -> microseconds {
        const auto seconds = static_cast<std::int64_t>(m.read64(address));
        const auto rest = static_cast<std::int32_t>(m.read32(address + 8));
        if (seconds < 0 || seconds > 100'000'000 || rest < 0 || rest >= 1'000'000) throw ServiceError{einval};
        return microseconds{seconds * 1'000'000 + rest};
    };
    const auto write_timeval = [](transmute::GuestMemory& m, std::uint64_t address, microseconds value) {
        m.write64(address, static_cast<std::uint64_t>(value.count() / 1'000'000));
        m.write64(address + 8, static_cast<std::uint64_t>(value.count() % 1'000'000));
    };
    install("_setitimer", [interval, read_timeval, write_timeval](auto& s, auto& m) -> std::uint64_t {
        const auto which = static_cast<std::uint32_t>(s.x[0]);
        if (which > 2) throw ServiceError{einval};
        std::optional<TimerValue> requested;
        if (s.x[1]) {
            validate(m, s.x[1], 32, false);
            const auto period = read_timeval(m, s.x[1]), value = read_timeval(m, s.x[1] + 16);
            requested = TimerValue{value, period};
        }
        if (s.x[2]) validate(m, s.x[2], 32, true);
        const auto previous = interval(which, requested);
        if (s.x[2]) {
            write_timeval(m, s.x[2], previous.second);
            write_timeval(m, s.x[2] + 16, previous.first);
        }
        return 0;
    });
    install("_getitimer", [interval, write_timeval](auto& s, auto& m) -> std::uint64_t {
        const auto which = static_cast<std::uint32_t>(s.x[0]);
        if (which > 2) throw ServiceError{einval};
        validate(m, s.x[1], 32, true);
        const auto current = interval(which, std::nullopt);
        write_timeval(m, s.x[1], current.second);
        write_timeval(m, s.x[1] + 16, current.first);
        return 0;
    });
    // unsigned alarm(unsigned seconds): the previous timer's seconds left, rounded up.
    install("_alarm", [interval](auto& s, auto&) -> std::uint64_t {
        const auto previous = interval(0, TimerValue{microseconds{static_cast<std::int64_t>(static_cast<std::uint32_t>(s.x[0])) * 1'000'000}, {}});
        return static_cast<std::uint64_t>((previous.first.count() + 999'999) / 1'000'000);
    });
    // useconds_t ualarm(useconds_t value, useconds_t interval): the previous timer's microseconds left.
    install("_ualarm", [interval](auto& s, auto&) -> std::uint64_t {
        const auto previous = interval(0, TimerValue{microseconds{static_cast<std::uint32_t>(s.x[0])}, microseconds{static_cast<std::uint32_t>(s.x[1])}});
        return static_cast<std::uint64_t>(std::min<std::int64_t>(previous.first.count(), UINT32_MAX));
    });

    // ---- libproc for this process and its children ----
    install("_proc_pidpath", [this](auto& s, auto& m) -> std::uint64_t {
        const auto pid = static_cast<std::uint32_t>(s.x[0]);
        if (!s.x[1] || !static_cast<std::uint32_t>(s.x[2])) throw ServiceError{einval};
        std::optional<std::string> path;
        if (pid == process_id()) { if (!context.executable.empty()) path = guest_path_string(context.executable); }
        else {
            // A running Alchemy process names its own image; else the program a child was started with.
            if (const auto record = process_tree::lookup(pid); record && !record->path.empty()) path = record->path;
            if (!path) {
                std::lock_guard lock(children_mutex);
                const auto found = children.find(pid);
                if (found != children.end() && !found->second.program.empty()) path = found->second.program;
            }
            if (!path) if (const auto image = host::process::image_path(pid)) path = guest_path_string(utf8_path(*image));
        }
        if (!path) throw ServiceError{esrch_error};
        if (path->size() + 1 > std::min<std::uint64_t>(static_cast<std::uint32_t>(s.x[2]), 4096)) throw ServiceError{enomem};
        validate(m, s.x[1], path->size() + 1, true);
        put_text(m, s.x[1], *path);
        return path->size();
    }, 0);

    // ---- popen, pclose, system: the built-in shell ----
    const auto open_command = [this, base_request, start, current_environment](auto& s, auto& m, bool counted) -> std::uint64_t {
        libc_hooks.notify(LibcHooks::cstring, s.x[0]);
        libc_hooks.notify(LibcHooks::cstring, s.x[1]);
        const auto command = text(m, s.x[0]);
        const auto mode = text(m, s.x[1], 8);
        const bool reading = !mode.empty() && mode[0] == 'r';
        if (mode.empty() || (mode[0] != 'r' && mode[0] != 'w') || mode.find_first_not_of("rwe", 1) != std::string::npos ||
            mode.find_first_of("rw", 1) != std::string::npos) throw ServiceError{einval};
        ChildSlot reservation(*this);
        const auto ends = create_pipe(true, reading ? PopenEnd::reader : PopenEnd::writer);
        const int ours = reading ? ends[0] : ends[1], theirs = reading ? ends[1] : ends[0];
        std::uint64_t address{};
        try {
            // fdopen can reject a counted stream. Reserve the FILE and its
            // command ownership before the child can produce any side effects.
            libc_hooks.notify(LibcHooks::cstring, s.x[1]);
            address = new_stream(ours, std::nullopt, counted);
            {
                std::lock_guard lock(mutex);
                auto& file = streams.at(address);
                file.orientation = -1;
                file.popen_pid = 0;
            }
            auto request = base_request(current_environment());
            FdOverlay table = snapshot_table<Impl, FdOverlay>(*this, request.cwd, request.umask, true);
            {
                struct Scope { FdOverlay*& slot; FdOverlay* previous; ~Scope() { slot = previous; } } scope{overlay, overlay};
                overlay = &table;
                const int target = reading ? 1 : 0;
                if (theirs == target) set_descriptor_cloexec(target, false);
                else static_cast<void>(duplicate(theirs, 0, target));
            }
            request.fds = child_descriptors(table);
            std::vector<std::string> argv{"sh", "-c", command};
            request.target = ExecTarget{"sh", context.executable, "/bin/sh", std::move(argv)};
            if (mode.find('e') == std::string::npos) set_descriptor_cloexec(ours, false);
            const auto spawned = start(request, "/bin/sh", &reservation);
            std::lock_guard lock(mutex);
            streams.at(address).popen_pid = spawned.pid;
        } catch (...) {
            try { static_cast<void>(close(theirs)); } catch (...) {}
            try {
                if (address) static_cast<void>(close_stream(m, stream(address)));
                else static_cast<void>(close(ours));
            } catch (...) {}
            throw;
        }
        // The shell owns its copy now. A close error here must not lose the pid.
        try { static_cast<void>(close(theirs)); } catch (const ServiceError&) {}
        return address;
    };
    for (const bool counted : {true, false})
        install(counted ? "_popen" : "_popen$DARWIN_EXTSN", [open_command, counted](auto& s, auto& m) {
            return open_command(s, m, counted);
        }, 0);
    install("_pclose", [this, wait_child](auto& s, auto& m) -> std::uint64_t {
        libc_hooks.notify(LibcHooks::read, s.x[0], guest_file_size);
        std::uint32_t pid;
        {
            std::lock_guard lock(mutex);
            const auto found = streams.find(s.x[0]);
            if (found == streams.end() || !found->second.popen_pid.value_or(0)) throw ServiceError{echild};
            pid = *found->second.popen_pid;
            found->second.popen_pid = 0;
        }
        libc_hooks.file(s.x[0]);
        std::optional<ServiceError> failure;
        try { static_cast<void>(close_stream(m, stream(s.x[0]))); }
        catch (const ServiceError& error) { failure = error; }
        const auto status = wait_child(pid, 4).second;
        if (failure) throw *failure;
        return status;
    });
    install("_system", [this, base_request, start, wait_child, current_environment](auto& s, auto& m) -> std::uint64_t {
        if (!s.x[0]) return 1;   // a command processor is available (the built-in shell)
        ChildSlot reservation(*this);
        auto request = base_request(current_environment());
        FdOverlay table = snapshot_table<Impl, FdOverlay>(*this, request.cwd, request.umask);
        request.fds = child_descriptors(table);
        std::vector<std::string> argv{"sh", "-c", text(m, s.x[0])};
        request.target = ExecTarget{"sh", context.executable, "/bin/sh", std::move(argv)};
        try {
            const auto spawned = start(request, "/bin/sh", &reservation);
            return wait_child(spawned.pid, 4).second;
        } catch (const ServiceError&) { return 127U << 8; }
    }, UINT32_MAX);
}

} // namespace alchemy
