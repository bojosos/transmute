#pragma once

// The Alchemy process tree: what one Alchemy process can learn about another
// (docs/ALCHEMY_CHROME_AUDIT.md stage 5). Each process publishes a record
// (pid, parent, group, session, user, generation, start time, guest executable) in a
// named host object that lives exactly as long as the process. Any other
// Alchemy process reads it by pid (proc_pidinfo, proc_pidpath, proc_name,
// sysctl KERN_PROC_PID, kill(pid, 0), dispatch PROC sources), and Mach IPC
// keys remote processes and their dead-name notifications by it.
//
// Guest pids are host process ids: getpid() in a child equals the pid
// posix_spawn returned to its parent, and exec in place keeps the pid (the
// new image republishes the record under the same pid). A non-Alchemy host
// process is not part of the tree and is never found.
//
// pidversion is the generation of a pid, as in audit_token_t: a nonzero
// 31-bit value derived from the creation time of the host process that
// published the record, so every process computes the same value and a
// reused pid (or an exec'd image) has a different one.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace alchemy::process_tree {

struct Record {
    std::uint32_t pid{};          // guest pid
    std::uint32_t ppid{};         // guest parent pid (1 for a process started from the host)
    std::uint32_t pgid{};
    std::uint32_t sid{};          // guest session, used to validate terminal foreground groups
    std::uint32_t uid{};
    std::uint32_t gid{};
    std::uint32_t pidversion{};
    std::uint32_t host_pid{};     // the host process running the image (differs from pid after exec in place)
    std::uint64_t start_seconds{}, start_microseconds{};   // Unix time the image started
    std::string path;             // guest path of the executable ("" when unknown)
    std::string name;             // its last component
    std::string cwd;              // absolute guest working directory, empty if unknown
};

// Keep the published directory in sync after a successful process-wide chdir.
void set_cwd(std::string cwd);

// Publishes (or updates) this process's record. `record.pidversion`,
// `host_pid` and the start time are filled in when zero. The record lasts
// until this process ends. Returns the record as published.
Record publish(Record record);

// This process's published record, if any.
std::optional<Record> self();

// The record of a live Alchemy process.
std::optional<Record> lookup(std::uint32_t pid);

// Generation of a live Alchemy process; 0 when `pid` is not one.
std::uint32_t pidversion(std::uint32_t pid);

// A terminal belongs to the session across exec, even though a replacement
// image has a different pidversion. Zero if the leader is gone or no longer
// leads this session. A transient lookup failure returns no value.
std::optional<std::uint32_t> terminal_session_generation(std::uint32_t sid);

// Whether `pid` is a live Alchemy process (with that generation, when
// `version` is nonzero).
bool alive(std::uint32_t pid, std::uint32_t version = 0);

// Cooperative job control for a separate Alchemy child. A stop becomes
// observable only when the child reaches a provider boundary or stops itself.
// Checkpoints return the signals waiting for the guest once it can run.
std::uint32_t child_checkpoint();
bool stop_self(std::uint32_t signal, const std::function<void()>& on_stopped = {});
std::uint32_t child_change(std::uint32_t pid, std::uint32_t parent, bool stops, bool continues, bool consume);

// Signals from a parent to a separate guest process. The child publishes
// which signals require guest delivery and claims pending bits as they
// become unblocked. False leaves an uncaught default action to the parent.
void publish_signal_masks(std::uint32_t caught_or_blocked, std::uint32_t ignored);
bool signal_child(std::uint32_t pid, std::uint32_t parent, std::uint32_t signal);
std::uint32_t pending_parent_signals();
bool take_parent_signal(std::uint32_t bit);

// Cooperative signals from a shell child to its own virtual parent. The
// receiver opts in and drains coalesced bits outside the wait table lock.
void accept_child_signals();
bool signal_parent(std::uint32_t parent_generation, std::uint32_t signal);
std::uint32_t take_child_signals();

// Calls `on_exit(pid)` once when the process ends: on a host thread-pool
// thread (never a guest thread), and at once (on the caller's thread) when
// the process is already gone or has a different generation. Returns a token
// for unwatch_exit, or 0 when `on_exit` already ran.
std::uint64_t watch_exit(std::uint32_t pid, std::uint32_t version, std::function<void(std::uint32_t pid)> on_exit);

// Cancels a watch; when it returns, the callback is not running and never
// runs. Must not be called from that watch's own callback. False when the
// token is unknown (already fired or cancelled).
bool unwatch_exit(std::uint64_t token);

} // namespace alchemy::process_tree
