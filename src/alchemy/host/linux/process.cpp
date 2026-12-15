// Linux host backend, area "process".
//
// Children are started with fork + execve, so a suspended start is a gate:
// the child waits on a socket pair before it executes, and resume() sends it
// the go (Child::thread holds the parent's end). Until then the gate also
// carries descriptors to the child (send_to_gated_child), which it keeps
// across execve: DuplicateHandle into a suspended process. Handles in Spawn::inherit stay
// open under the same descriptor numbers in the child (their close-on-exec
// flag is cleared there); every other descriptor is closed at exec. A child's
// process Handle is a pidfd, which poll(2) reports readable once the child has
// ended; the child stays unreaped (waitid WNOWAIT) until its last handle is
// closed, so its pid is not reused meanwhile, as on Windows.
//
// duplicate_into another process hands the descriptor to that process's
// descriptor broker (fd_broker.cpp).
//
// Not done yet: end_with_parent (PR_SET_PDEATHSIG fires when the spawning
// thread exits, not the process, so it needs a subreaper).
#include "alchemy/host/linux/linux.hpp"
#include "alchemy/host/process.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <malloc.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

extern char** environ;

namespace alchemy::host::process {

namespace {

using linux_backend::fd_of;
using linux_backend::handle_of;
using linux_backend::last_error;

std::mutex g_lock;
// pidfd -> pid of the children and processes this backend opened, and the
// exit codes terminate() asked for.
std::map<int, pid_t>& pidfds() {
    static auto* map = new std::map<int, pid_t>;
    return *map;
}
std::map<pid_t, std::uint32_t>& forced_codes() {
    static auto* map = new std::map<pid_t, std::uint32_t>;
    return *map;
}
std::map<int, pid_t>& children() {   // pidfds of processes this process started (reaped by us)
    static auto* map = new std::map<int, pid_t>;
    return *map;
}
// Called with g_lock held after a successful termination request. Only
// direct children have a wait status and a matching cleanup at reap time.
void record_termination(pid_t pid, std::uint32_t code) {
    for (const auto& entry : children()) if (entry.second == pid) {
        forced_codes().try_emplace(pid, code);
        break;
    }
}
// A suspended launch already has a private sequenced-packet socket. After
// resume its reverse direction is unused. Cooperating children send their
// full exit code on it, since waitid only preserves the low byte.
std::map<pid_t, int>& exit_channels() {
    static auto* map = new std::map<pid_t, int>;
    return *map;
}
std::atomic<int> parent_channel{-1};

int pidfd_open(pid_t pid) { return static_cast<int>(syscall(SYS_pidfd_open, pid, 0)); }

std::optional<pid_t> pid_of(Handle process) {
    std::lock_guard guard(g_lock);
    const auto it = pidfds().find(fd_of(process));
    if (it == pidfds().end()) return std::nullopt;
    return it->second;
}

Handle remember(int pidfd, pid_t pid, bool child) {
    std::lock_guard guard(g_lock);
    pidfds()[pidfd] = pid;
    if (child) children()[pidfd] = pid;
    return handle_of(pidfd);
}

// Field `index` (1-based, after the command) of /proc/<pid>/stat.
std::optional<unsigned long long> stat_field(pid_t pid, int index) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    FILE* file = std::fopen(path, "re");
    if (!file) return std::nullopt;
    char buffer[1024];
    const auto n = std::fread(buffer, 1, sizeof(buffer) - 1, file);
    std::fclose(file);
    buffer[n] = 0;
    const char* p = std::strrchr(buffer, ')');
    for (int field = 3; p && field <= index; ++field) {
        p = std::strchr(p + 1, ' ');
        if (p && field == index) return std::strtoull(p + 1, nullptr, 10);
    }
    return std::nullopt;
}

// One estimate of the boot epoch for wall-clock timestamps in this process.
std::uint64_t boot_time_ns() {
    static const std::uint64_t boot = [] {
        timespec real{}, boot{};
        clock_gettime(CLOCK_REALTIME, &real);
        clock_gettime(CLOCK_BOOTTIME, &boot);
        return (static_cast<std::uint64_t>(real.tv_sec) - static_cast<std::uint64_t>(boot.tv_sec)) * 1000000000u +
               static_cast<std::uint64_t>(real.tv_nsec) - static_cast<std::uint64_t>(boot.tv_nsec);
    }();
    return boot;
}

std::uint32_t code_of(pid_t pid, const siginfo_t& info) {
    {
        std::lock_guard guard(g_lock);
        // A signal sent to a zombie can succeed without affecting its status.
        if (info.si_code == CLD_KILLED && info.si_status == SIGKILL) {
            if (const auto it = forced_codes().find(pid); it != forced_codes().end()) return it->second;
        }
        const auto channel = exit_channels().find(pid);
        if (info.si_code == CLD_EXITED && channel != exit_channels().end()) {
            std::uint32_t code{};
            ssize_t count;
            // Multiple waiters may inspect the same unreaped child.
            do {
                count = ::recv(channel->second, &code, sizeof(code), MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT);
            } while (count < 0 && errno == EINTR);
            if (count == sizeof(code) && (code & 255U) == static_cast<std::uint32_t>(info.si_status)) return code;
        }
    }
    if (info.si_code == CLD_EXITED) return static_cast<std::uint32_t>(info.si_status);
    return 128u + static_cast<std::uint32_t>(info.si_status);   // ended by a signal: the shell's convention
}

// Stops this thread for good (suspend_other_threads).
void park(int) {
    for (;;) pause();
}

} // namespace

std::uint32_t current_pid() noexcept { return static_cast<std::uint32_t>(getpid()); }
std::uint64_t current_thread_id() noexcept { return static_cast<std::uint64_t>(syscall(SYS_gettid)); }

Handle standard_handle(Standard which) noexcept {
    const int fd = which == Standard::input ? 0 : which == Standard::output ? 1 : 2;
    // A standard stream inherited across exec has CLOEXEC clear. A private
    // pipe or file can occupy a missing slot before we launch a child.
    const int flags = fcntl(fd, F_GETFD);
    return flags < 0 || (flags & FD_CLOEXEC) ? Handle{} : handle_of(fd);
}

Result<Usage> usage(std::uint32_t host_pid) {
    Usage u;
    if (host_pid == 0 || host_pid == current_pid()) {
        rusage self{};
        getrusage(RUSAGE_SELF, &self);
        u.user_ns = static_cast<std::uint64_t>(self.ru_utime.tv_sec) * 1000000000u + static_cast<std::uint64_t>(self.ru_utime.tv_usec) * 1000u;
        u.system_ns = static_cast<std::uint64_t>(self.ru_stime.tv_sec) * 1000000000u + static_cast<std::uint64_t>(self.ru_stime.tv_usec) * 1000u;
        u.resident_peak = static_cast<std::uint64_t>(self.ru_maxrss) * 1024u;
        u.page_faults = static_cast<std::uint64_t>(self.ru_minflt + self.ru_majflt);
        host_pid = current_pid();
    }
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%u/status", host_pid);
    FILE* status = std::fopen(path, "re");
    if (!status) return errno == ENOENT ? Error::not_found : last_error();
    char line[256];
    while (std::fgets(line, sizeof(line), status)) {
        unsigned long long kilobytes = 0;
        if (std::sscanf(line, "VmRSS: %llu", &kilobytes) == 1) u.resident = kilobytes * 1024;
        else if (std::sscanf(line, "VmHWM: %llu", &kilobytes) == 1) u.resident_peak = kilobytes * 1024;
        // Committed private memory: the writable private mappings (VmData), as Windows counts commit.
        else if (std::sscanf(line, "VmData: %llu", &kilobytes) == 1) u.private_bytes = kilobytes * 1024;
        else if (host_pid == current_pid() && std::sscanf(line, "VmSize: %llu", &kilobytes) == 1) u.virtual_size = kilobytes * 1024;
    }
    std::fclose(status);
    if (host_pid != current_pid()) {
        const long ticks = sysconf(_SC_CLK_TCK);
        if (const auto user = stat_field(static_cast<pid_t>(host_pid), 14)) u.user_ns = *user * 1000000000ull / static_cast<unsigned long long>(ticks);
        if (const auto system = stat_field(static_cast<pid_t>(host_pid), 15)) u.system_ns = *system * 1000000000ull / static_cast<unsigned long long>(ticks);
    }
    return u;
}

static CpuUsage cpu_sample(const rusage& self) {
    CpuUsage t;
    t.user_ns = static_cast<std::uint64_t>(self.ru_utime.tv_sec) * 1000000000u + static_cast<std::uint64_t>(self.ru_utime.tv_usec) * 1000u;
    t.system_ns = static_cast<std::uint64_t>(self.ru_stime.tv_sec) * 1000000000u + static_cast<std::uint64_t>(self.ru_stime.tv_usec) * 1000u;
    return t;
}

Result<CpuUsage> cpu_usage() {
    rusage self{};
    if (getrusage(RUSAGE_SELF, &self) != 0) return last_error();
    return cpu_sample(self);
}

Result<ThreadUsage> thread_usage() {
    rusage self{};
    if (getrusage(RUSAGE_THREAD, &self) != 0) return last_error();
    return cpu_sample(self);
}

Result<MemoryUsage> memory_usage() {
    const auto u = usage(0);
    if (!u) return u.error();
    MemoryUsage m;
    m.private_bytes = u->private_bytes;
    const auto heap = mallinfo2();
    m.heap_committed_bytes = heap.arena + heap.hblkhd;
    return m;
}

Result<int> priority() {
    errno = 0;
    const int nice = getpriority(PRIO_PROCESS, 0);
    if (nice == -1 && errno) return last_error();
    return nice;
}

Status set_priority(int nice) {
    if (setpriority(PRIO_PROCESS, 0, nice) != 0) return last_error();
    return {};
}

// Background mode is a nice value of 10, for this thread or every thread.
// Leaving it lowers the nice value again, which Linux refuses an unprivileged
// process (RLIMIT_NICE; Darwin allows leaving PRIO_DARWIN_BG): that reports
// Error::access_denied rather than pretending.
Status set_background(bool whole_process, bool background) {
    const int nice = background ? 10 : 0;
    const auto apply = [&](id_t thread) { return setpriority(PRIO_PROCESS, thread, nice) == 0; };
    if (!whole_process) {
        if (!apply(static_cast<id_t>(syscall(SYS_gettid)))) return last_error();
        return {};
    }
    DIR* tasks = opendir("/proc/self/task");
    if (!tasks) return last_error();
    Status result;
    while (const dirent* entry = readdir(tasks)) {
        const auto tid = static_cast<id_t>(std::strtol(entry->d_name, nullptr, 10));
        if (tid > 0 && !apply(tid) && result) result = last_error();
    }
    closedir(tasks);
    return result;
}

Result<std::vector<Entry>> list() {
    std::vector<Entry> entries;
    DIR* proc = opendir("/proc");
    if (!proc) return last_error();
    while (const dirent* entry = readdir(proc)) {
        char* end = nullptr;
        const auto pid = std::strtoul(entry->d_name, &end, 10);
        if (!pid || *end) continue;
        const auto parent = stat_field(static_cast<pid_t>(pid), 4);
        entries.push_back({static_cast<std::uint32_t>(pid), static_cast<std::uint32_t>(parent.value_or(0))});
    }
    closedir(proc);
    return entries;
}

std::optional<std::string> environment(std::string_view name) {
    const char* value = std::getenv(std::string(name).c_str());
    if (!value) return std::nullopt;
    return std::string(value);
}

Status set_environment(std::string_view name, std::optional<std::string_view> value) {
    const std::string key(name);
    const int result = value ? setenv(key.c_str(), std::string(*value).c_str(), 1) : unsetenv(key.c_str());
    if (result != 0) return last_error();
    return {};
}

std::vector<std::string> environment_block() {
    std::vector<std::string> block;
    for (char** entry = environ; entry && *entry; ++entry) block.emplace_back(*entry);
    return block;
}

Result<std::uint32_t> exit_code(Handle process) {
    const auto pid = pid_of(process);
    if (!pid) return Error::bad_handle;
    siginfo_t info{};
    if (waitid(P_PIDFD, static_cast<id_t>(fd_of(process)), &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
        if (errno != ECHILD) return last_error();
        // Not our child: it has ended once the pidfd is readable; its code is not ours to read.
        pollfd fd{fd_of(process), POLLIN, 0};
        return poll(&fd, 1, 0) == 1 ? Result<std::uint32_t>(0u) : Result<std::uint32_t>(Error::busy);
    }
    if (info.si_pid == 0) return Error::busy;
    return code_of(*pid, info);
}

Result<std::uint32_t> wait_exit(Handle process) {
    const auto pid = pid_of(process);
    if (!pid) return Error::bad_handle;
    for (;;) {
        siginfo_t info{};
        if (waitid(P_PIDFD, static_cast<id_t>(fd_of(process)), &info, WEXITED | WNOWAIT) == 0) return code_of(*pid, info);
        if (errno == EINTR) continue;
        if (errno != ECHILD) return last_error();
        pollfd fd{fd_of(process), POLLIN, 0};
        while (poll(&fd, 1, -1) < 0 && errno == EINTR) {
        }
        return 0u;
    }
}

Status terminate(Handle process, std::uint32_t code) {
    std::lock_guard guard(g_lock);
    const auto pid = pidfds().find(fd_of(process));
    if (pid == pidfds().end()) return Error::bad_handle;
    if (syscall(SYS_pidfd_send_signal, fd_of(process), SIGKILL, nullptr, 0) != 0) return last_error();
    record_termination(pid->second, code);
    return {};
}

Status terminate_pid(std::uint32_t host_pid, std::uint32_t code) {
    if (!host_pid || host_pid > INT_MAX) return Error::invalid_argument;
    std::lock_guard guard(g_lock);
    if (kill(static_cast<pid_t>(host_pid), SIGKILL) != 0) return last_error();
    record_termination(static_cast<pid_t>(host_pid), code);
    return {};
}

Status adopt_exit_channel(Handle channel) {
    if (channel.value <= 3 || channel.value > static_cast<std::uintptr_t>(INT_MAX)) return Error::bad_handle;
    const int fd = fd_of(channel);
    int type = 0, domain = 0;
    socklen_t length = sizeof(type);
    if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) != 0 || type != SOCK_SEQPACKET ||
        ::getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &length) != 0 || domain != AF_UNIX)
        return Error::bad_handle;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return last_error();
    int empty = -1;
    if (!parent_channel.compare_exchange_strong(empty, fd)) return Error::busy;
    return {};
}

void report_exit(std::uint32_t code) noexcept {
    if (code <= 255) return;
    const int fd = parent_channel.load();
    if (fd < 0) return;
    while (::send(fd, &code, sizeof(code), MSG_NOSIGNAL | MSG_DONTWAIT) < 0 && errno == EINTR) {}
}

void terminate_self(std::uint32_t code) noexcept {
    report_exit(code);
    _exit(static_cast<int>(code));
}

void suspend_other_threads() noexcept {
    const int parking = SIGRTMIN + 4;
    struct sigaction action {};
    action.sa_handler = &park;
    sigfillset(&action.sa_mask);
    sigaction(parking, &action, nullptr);
    const auto self = static_cast<pid_t>(syscall(SYS_gettid));
    DIR* tasks = opendir("/proc/self/task");
    if (!tasks) return;
    while (const dirent* entry = readdir(tasks)) {
        const auto tid = static_cast<pid_t>(std::strtol(entry->d_name, nullptr, 10));
        if (tid > 0 && tid != self) syscall(SYS_tgkill, getpid(), tid, parking);
    }
    closedir(tasks);
}

Result<std::uint64_t> start_id(std::uint32_t host_pid) {
    // Field 22 is the kernel's start tick since boot. Different processes
    // sample CLOCK_REALTIME and CLOCK_BOOTTIME at slightly different instants,
    // so adding their own boot_time_ns() would break exact comparisons.
    const auto pid = host_pid ? static_cast<pid_t>(host_pid) : getpid();
    const auto ticks = stat_field(pid, 22);
    if (!ticks) return Error::not_found;
    return static_cast<std::uint64_t>(*ticks);
}

Result<std::uint64_t> start_time(std::uint32_t host_pid) {
    const auto ticks = start_id(host_pid);
    if (!ticks) return ticks.error();
    return boot_time_ns() + *ticks * 1000000000ull / static_cast<unsigned long long>(sysconf(_SC_CLK_TCK));
}

Result<Handle> open(std::uint32_t host_pid) {
    const int fd = pidfd_open(static_cast<pid_t>(host_pid));
    if (fd < 0) return errno == ESRCH ? Error::not_found : last_error();
    return remember(fd, static_cast<pid_t>(host_pid), false);
}

Result<bool> is_running(std::uint32_t host_pid) {
    if (kill(static_cast<pid_t>(host_pid), 0) == 0) {
        // A zombie has ended: it only waits to be reaped.
        char path[64];
        std::snprintf(path, sizeof(path), "/proc/%u/stat", host_pid);
        FILE* file = std::fopen(path, "re");
        if (!file) return true;
        char buffer[512];
        const auto n = std::fread(buffer, 1, sizeof(buffer) - 1, file);
        std::fclose(file);
        buffer[n] = 0;
        const char* state = std::strrchr(buffer, ')');
        return !(state && state[1] == ' ' && state[2] == 'Z');
    }
    return errno == ESRCH ? Error::not_found : errno == EPERM ? Result<bool>(true) : last_error();
}

Result<std::string> image_path(std::uint32_t host_pid) {
    char link[64], target[4096];
    std::snprintf(link, sizeof(link), "/proc/%u/exe", host_pid);
    const auto length = readlink(link, target, sizeof(target) - 1);
    if (length <= 0) return errno == ENOENT ? Error::not_found : last_error();
    return std::string(target, static_cast<std::size_t>(length));
}

namespace {
// Suspended children still waiting on their gate (pid -> our end of it).
std::mutex g_gates_lock;
std::map<std::uint32_t, int>& gates() {
    static auto* map = new std::map<std::uint32_t, int>;
    return *map;
}
} // namespace

Result<Child> spawn(const Spawn& options) {
    const bool report_exit_code = !options.exit_channel_option.empty();
    if (report_exit_code && !options.suspended) return Error::invalid_argument;
    std::vector<std::string> arguments;
    arguments.push_back(options.program);
    if (report_exit_code) {
        arguments.emplace_back(options.exit_channel_option);
        arguments.emplace_back(); // handle filled in after socketpair
    }
    for (const auto& argument : options.arguments) arguments.push_back(argument);
    std::vector<char*> argv;
    for (auto& argument : arguments) argv.push_back(argument.data());
    argv.push_back(nullptr);
    std::vector<int> inherit;
    for (const auto handle : options.inherit) inherit.push_back(fd_of(handle));
    int standard[3] = {options.standard_input ? fd_of(options.standard_input) : -1,
                       options.standard_output ? fd_of(options.standard_output) : -1,
                       options.standard_error ? fd_of(options.standard_error) : -1};
    // Inherit preserves descriptor numbers, whereas standard streams are
    // remapped. Never silently replace an explicitly inherited handle.
    for (const int fd : inherit) {
        if (fd < 0) return Error::bad_handle;
        if (fd < 3 && standard[fd] != fd) return Error::invalid_argument;
    }
    // A pipe can reuse a closed standard descriptor. Save low sources before
    // the first dup2, including identity maps (dup2(fd, fd) keeps CLOEXEC).
    OwnedHandle staged[3];
    for (int index = 0; index < 3; ++index) {
        if (standard[index] < 0 || standard[index] >= 3) continue;
        const int moved = fcntl(standard[index], F_DUPFD_CLOEXEC, 3);
        if (moved < 0) return last_error();
        staged[index].reset(handle_of(moved));
        standard[index] = moved;
    }
    // A suspended start returns to the caller before exec, so it only
    // needs the gate. Other starts use a pipe to report exec errors.
    int gate[2] = {-1, -1}, report[2] = {-1, -1};
    if (options.suspended) {
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, gate) != 0) return last_error();
    } else if (pipe2(report, O_CLOEXEC) != 0) return last_error();
    // The parent may have closed a standard stream. Keep both ends out of
    // the descriptors that the child will replace before exec.
    auto& endpoints = options.suspended ? gate : report;
    for (auto& fd : endpoints) {
        if (fd >= 3) continue;
        const int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (moved < 0) {
            const auto error = last_error();
            ::close(endpoints[0]); ::close(endpoints[1]);
            return error;
        }
        ::close(fd);
        fd = moved;
    }
    OwnedHandle channel;
    if (report_exit_code) {
        // Child::thread is closed immediately after resume. Keep a separate
        // reference for exit_code, released with the process handle.
        channel.reset(handle_of(fcntl(gate[1], F_DUPFD_CLOEXEC, 3)));
        if (!channel) {
            const auto error = last_error();
            ::close(gate[0]); ::close(gate[1]);
            return error;
        }
        arguments[2] = std::to_string(handle_of(gate[0]).value);
        argv[2] = arguments[2].data();
    }
    const pid_t pid = fork();
    if (pid < 0) {
        const auto error = last_error();
        ::close(endpoints[0]); ::close(endpoints[1]);
        return error;
    }
    if (pid == 0) {
        // The child: async-signal-safe calls only until execve.
        const auto fail = [&](int error) {
            if (report[1] >= 0) static_cast<void>(::write(report[1], &error, sizeof(error)));
            _exit(127);
        };
        if (options.new_group || options.detached) setsid();
        for (int fd = 0; fd < 3; ++fd) {
            if (standard[fd] < 0) {
                const int null_fd = ::open("/dev/null", fd == 0 ? O_RDONLY : O_WRONLY);
                if (null_fd < 0) fail(errno);
                if (null_fd != fd) {
                    if (dup2(null_fd, fd) < 0) fail(errno);
                    ::close(null_fd);
                }
            } else if (dup2(standard[fd], fd) < 0) {
                fail(errno);
            }
        }
        syscall(SYS_close_range, 3u, ~0u, 4u /* CLOSE_RANGE_CLOEXEC */);
        for (const int fd : inherit) if (fcntl(fd, F_SETFD, 0) < 0) fail(errno);
        if (!options.working_directory.empty() && chdir(options.working_directory.c_str()) != 0) fail(errno);
        if (gate[0] >= 0) {
            // Waits for the go (one byte) or the parent's end closing. Until
            // then a message 'f' carries a descriptor (send_descriptor): it is
            // kept, without close-on-exec, and its number goes back.
            ::close(gate[1]);
            if (channel) ::close(fd_of(channel.get()));
            for (;;) {
                char kind = 0;
                iovec part{&kind, 1};
                alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
                msghdr message{};
                message.msg_iov = &part;
                message.msg_iovlen = 1;
                message.msg_control = control;
                message.msg_controllen = sizeof(control);
                const auto got = ::recvmsg(gate[0], &message, 0);
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0 || kind != 'f') break;
                std::int32_t received = -1;
                for (auto* header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header))
                    if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS)
                        std::memcpy(&received, CMSG_DATA(header), sizeof(received));
                while (::send(gate[0], &received, sizeof(received), MSG_NOSIGNAL) < 0 && errno == EINTR) {
                }
            }
        }
        if (report_exit_code && fcntl(gate[0], F_SETFD, 0) < 0) fail(errno);
        execve(options.program.c_str(), argv.data(), environ);
        fail(errno);
    }
    if (gate[0] >= 0) ::close(gate[0]);
    if (!options.suspended) {
        ::close(report[1]);
        int error = 0;
        ssize_t got;
        do {
            got = ::read(report[0], &error, sizeof(error));
        } while (got < 0 && errno == EINTR);
        ::close(report[0]);
        if (got == static_cast<ssize_t>(sizeof(error))) {
            waitpid(pid, nullptr, 0);
            errno = error;
            return error == E2BIG ? Error::out_of_range : last_error();
        }
    }
    const int pidfd = pidfd_open(pid);
    if (pidfd < 0) {
        const auto error = last_error();
        kill(pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        if (gate[1] >= 0) ::close(gate[1]);
        return error;
    }
    Child child;
    child.pid = static_cast<std::uint32_t>(pid);
    child.process = remember(pidfd, pid, true);
    if (channel) {
        std::lock_guard guard(g_lock);
        exit_channels()[pid] = fd_of(channel.release());
    }
    child.thread = gate[1] >= 0 ? handle_of(gate[1]) : handle_of(fcntl(pidfd, F_DUPFD_CLOEXEC, 0));
    if (gate[1] >= 0) {
        std::lock_guard guard(g_gates_lock);
        gates()[child.pid] = gate[1];
    }
    return child;
}

Status resume(Handle thread) {
    std::lock_guard guard(g_gates_lock);
    const char go = 1;
    ssize_t sent;
    do {
        sent = ::send(fd_of(thread), &go, 1, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    if (sent != 1 && errno != EPIPE) return last_error();
    for (auto it = gates().begin(); it != gates().end(); ++it)
        if (it->second == fd_of(thread)) {
            gates().erase(it);
            break;
        }
    return {};
}

Result<Handle> inheritable(Handle handle) { return host::duplicate(handle); }

Result<Piped> spawn_piped(std::string_view program, std::span<const std::string> arguments) {
    int in[2], out[2], err[2];
    if (pipe2(in, O_CLOEXEC) != 0) return last_error();
    if (pipe2(out, O_CLOEXEC) != 0) { ::close(in[0]); ::close(in[1]); return last_error(); }
    if (pipe2(err, O_CLOEXEC) != 0) { ::close(in[0]); ::close(in[1]); ::close(out[0]); ::close(out[1]); return last_error(); }
    Spawn options;
    options.program = std::string(program);
    options.arguments.assign(arguments.begin(), arguments.end());
    options.standard_input = handle_of(in[0]);
    options.standard_output = handle_of(out[1]);
    options.standard_error = handle_of(err[1]);
    auto child = spawn(options);
    ::close(in[0]); ::close(out[1]); ::close(err[1]);
    if (!child) {
        ::close(in[1]); ::close(out[0]); ::close(err[0]);
        return child.error();
    }
    host::close(child->thread);
    return Piped{child->process, child->pid, handle_of(in[1]), handle_of(out[0]), handle_of(err[0])};
}

Result<std::uint64_t> duplicate_into(Handle handle, std::uint32_t target_pid) {
    const auto remote = linux_backend::send_descriptor(fd_of(handle), target_pid);
    if (!remote) return remote.error();
    return handle_of(*remote).value;
}

} // namespace alchemy::host::process

namespace alchemy::host::linux_backend {

// A closed child pidfd: reap the child (now or, if it still runs, when it ends).
void forget_process(int fd) noexcept {
    using namespace process;
    {
        // A gate closed without a resume: the child runs on (its read ends).
        std::lock_guard guard(g_gates_lock);
        for (auto it = gates().begin(); it != gates().end(); ++it)
            if (it->second == fd) {
                // A second reference can still be open to read the child's
                // result. End only the outgoing half, releasing recvmsg.
                ::shutdown(fd, SHUT_WR);
                gates().erase(it);
                break;
            }
    }
    pid_t pid = 0;
    {
        std::lock_guard guard(g_lock);
        pidfds().erase(fd);
        const auto it = children().find(fd);
        if (it == children().end()) return;
        pid = it->second;
        children().erase(it);
        forced_codes().erase(pid);
        const auto channel = exit_channels().find(pid);
        if (channel != exit_channels().end()) {
            ::close(channel->second);
            exit_channels().erase(channel);
        }
    }
    if (waitpid(pid, nullptr, WNOHANG) == 0) {
        try {
            std::thread([pid] { waitpid(pid, nullptr, 0); }).detach();
        } catch (...) {
        }
    }
}

// A descriptor for a child still waiting on its gate (spawn with suspended):
// the child keeps it across execve under the number it sends back.
// Error::not_found when `pid` is no such child.
Result<int> send_to_gated_child(int fd, std::uint32_t pid) {
    using namespace process;
    std::lock_guard guard(g_gates_lock);
    const auto it = gates().find(pid);
    if (it == gates().end()) return Error::not_found;
    const int gate = it->second;
    char kind = 'f';
    iovec part{&kind, 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
    msghdr message{};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(header), &fd, sizeof(int));
    if (::sendmsg(gate, &message, MSG_NOSIGNAL) < 0) return last_error();
    std::int32_t remote = -1;
    ssize_t got = 0;
    while ((got = ::recv(gate, &remote, sizeof(remote), 0)) < 0 && errno == EINTR) {
    }
    if (got != static_cast<ssize_t>(sizeof(remote)) || remote < 0) return Error::io;
    return static_cast<int>(remote);
}

} // namespace alchemy::host::linux_backend
