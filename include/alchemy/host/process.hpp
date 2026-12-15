#pragma once

// Host area "process" (owner: r1). The rules are in include/alchemy/host/host.hpp. Processes:
// spawn, wait, exit watching, pids, environment, standard handles, host modules.

#include "alchemy/host/host.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace alchemy::host::process {

// The host process id of this process.
[[nodiscard]] std::uint32_t current_pid() noexcept;
// The host thread id of the calling thread: never 0, distinct among live threads.
[[nodiscard]] std::uint64_t current_thread_id() noexcept;

// This process's standard input, output or error (borrowed: never close it);
// an empty Handle when the process has none.
enum class Standard : std::uint8_t { input, output, error };
[[nodiscard]] Handle standard_handle(Standard which) noexcept;

// CPU time and memory of a host process (getrusage, task_info, proc_pidinfo).
struct Usage {
    std::uint64_t user_ns{}, system_ns{};     // CPU time
    std::uint64_t resident{}, resident_peak{}; // bytes in physical memory (working set) and its peak
    std::uint64_t private_bytes{};            // committed private memory (the footprint)
    std::uint64_t virtual_size{};             // address space in use (this process only; 0 for others)
    std::uint64_t page_faults{};
};
// `host_pid` 0 is this process. A process this one may not query fails
// with Error::not_found or Error::access_denied.
[[nodiscard]] Result<Usage> usage(std::uint32_t host_pid = 0);
// A CPU-only query for interval timers. Avoid collecting memory statistics
// or opening process status files when sampling user and kernel clocks.
struct CpuUsage {
    std::uint64_t user_ns{}, system_ns{};
};
[[nodiscard]] Result<CpuUsage> cpu_usage();
using ThreadUsage = CpuUsage;
[[nodiscard]] Result<ThreadUsage> thread_usage();
// This process's memory: its private committed bytes, and the committed bytes of
// the host heap that malloc and new use (diagnostics: ALCHEMY_FX_STATS).
struct MemoryUsage {
    std::uint64_t private_bytes{}, heap_committed_bytes{};
};
[[nodiscard]] Result<MemoryUsage> memory_usage();
// Scheduling priority of this process as a nice value, -20 (highest) to 20 (getpriority/setpriority):
// set_priority picks the host priority class nearest to `nice` (never a real-time one) and priority reports
// the class as a nice value. set_background puts this process (whole_process) or the calling thread in or out
// of the host's background mode (PRIO_DARWIN_BG): lower CPU, I/O and memory priority.
[[nodiscard]] Result<int> priority();
[[nodiscard]] Status set_priority(int nice);
[[nodiscard]] Status set_background(bool whole_process, bool background);

// The host processes now running (proc_listpids, sysctl KERN_PROC).
struct Entry { std::uint32_t pid{}, parent{}; };
[[nodiscard]] Result<std::vector<Entry>> list();
// A host environment variable (UTF-8); empty when unset.
[[nodiscard]] std::optional<std::string> environment(std::string_view name);
// Sets (or, with no value, removes) a host environment variable of this
// process, inherited by the children it starts.
[[nodiscard]] Status set_environment(std::string_view name, std::optional<std::string_view> value);
// The whole host environment of this process, as "NAME=value" (UTF-8).
[[nodiscard]] std::vector<std::string> environment_block();

// Child and other host processes. A process Handle (from spawning) is
// signalled for sync::wait_any when the process ends; close it with
// host::close.
// The exit code of an ended process; Error::busy while it still runs. A process has
// ended once its exit code is set, which can be well before its handle is signalled:
// the host tears a large address space down first (tens of seconds on a loaded machine).
[[nodiscard]] Result<std::uint32_t> exit_code(Handle process);
// Waits until a process has ended in exit_code's sense and returns its exit code.
[[nodiscard]] Result<std::uint32_t> wait_exit(Handle process);
// A cooperating child on a host with narrow exit codes takes ownership
// of the channel passed by spawn and reports the full code before exit.
// terminate_self reports automatically. With no channel, report_exit is a no-op.
[[nodiscard]] Status adopt_exit_channel(Handle channel);
void report_exit(std::uint32_t code) noexcept;
// Ends a process with `exit_code` (kill(2) of a process that cannot run a
// handler): by handle, or by host pid.
[[nodiscard]] Status terminate(Handle process, std::uint32_t exit_code);
[[nodiscard]] Status terminate_pid(std::uint32_t host_pid, std::uint32_t exit_code);
// Ends this process at once with `exit_code`: no exit handlers, no flushing.
[[noreturn]] void terminate_self(std::uint32_t exit_code) noexcept;
// Suspends every other thread of this process (exec in place: the old image
// never runs again).
void suspend_other_threads() noexcept;
// When a host process started (0: this process), in nanoseconds since the
// Unix epoch. Conversion to wall time can differ across observers.
// Error::not_found / Error::access_denied as is_running.
[[nodiscard]] Result<std::uint64_t> start_time(std::uint32_t host_pid = 0);
// Opaque creation value for comparing a PID across processes and detecting
// its reuse. Compare only together with the PID. Zero PID means this process.
[[nodiscard]] Result<std::uint64_t> start_id(std::uint32_t host_pid = 0);
// A handle to a running host process, for sync::wait_any (signalled when it
// ends) and sync::watch_once; holding it keeps its pid from being reused.
[[nodiscard]] Result<Handle> open(std::uint32_t host_pid);
// Whether a host process is running; Error::not_found when there is none,
// Error::access_denied when this process may not ask.
[[nodiscard]] Result<bool> is_running(std::uint32_t host_pid);
// The host path of a running process's executable.
[[nodiscard]] Result<std::string> image_path(std::uint32_t host_pid);
// A general child process (the Darwin process model's children): `program`
// with `arguments` (UTF-8; quoted for the host by the backend). The child
// inherits exactly the handles in `inherit` (made with inheritable(), under
// the same values) and the standard handles given, and the host
// environment. It shares this process's console; without one it gets no
// window. A command line too long for the host fails with
// Error::out_of_range.
struct Spawn {
    std::string program;
    std::vector<std::string> arguments;
    std::string working_directory;            // empty: this process's
    Handle standard_input, standard_output, standard_error;   // empty: none
    std::vector<Handle> inherit;
    bool new_group{};                         // a new console process group (no console signals from ours)
    bool suspended{};                         // the child's first thread waits for resume()
    bool end_with_parent{};                   // the child ends when this process does (a kill-on-close job)
    // The child outlives this process (the session launchd): no console of its
    // own or ours, outside this process's children's job and, where the host's
    // job limits allow it, outside the jobs this process runs in. Ignores
    // end_with_parent.
    bool detached{};
    // For suspended launches of a cooperating program only. Where needed,
    // prepend this option and a decimal handle to the child's arguments.
    // The full code is available through both wait_exit and exit_code.
    std::string_view exit_channel_option{};
};
struct Child {
    Handle process, thread;                   // close both with host::close
    std::uint32_t pid{};
};
[[nodiscard]] Result<Child> spawn(const Spawn& options);
[[nodiscard]] Status resume(Handle thread);
// An inheritable duplicate of `handle` for Spawn::inherit (close it after
// the spawn).
[[nodiscard]] Result<Handle> inheritable(Handle handle);

// Starts `program arguments...` (UTF-8; the backend quotes them for the
// host) with its standard input, output and error each a new pipe, without a
// console window. The child inherits only its three pipe ends, and the host
// environment and working directory. Returned are the child's process
// handle and pid and this process's ends of the pipes: write `input` (close
// it for end of file), read `output` and `error` until they read 0 bytes.
// Close all four with host::close.
struct Piped {
    Handle process;
    std::uint32_t pid{};
    Handle input, output, error;
};
[[nodiscard]] Result<Piped> spawn_piped(std::string_view program, std::span<const std::string> arguments);
// A duplicate of `handle` owned by process `target_pid` (0: this process),
// as its value there: a descriptor handed to another process.
[[nodiscard]] Result<std::uint64_t> duplicate_into(Handle handle, std::uint32_t target_pid);

} // namespace alchemy::host::process
