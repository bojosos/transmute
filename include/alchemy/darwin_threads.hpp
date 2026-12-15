#pragma once

#include "alchemy/process_context.hpp"

#include <map>
#include <memory>
#include <span>
#include <vector>

namespace alchemy {

// Cooperative stop of a guest worker blocked in a libSystem wait while the
// process exits. Deliberately not a std::exception: engines wrap those into
// diagnostics, while this one unwinds the worker's dispatcher unchanged and the
// worker ends without an error report. Throw it only on worker engines.
struct GuestThreadStop {};
// True when the calling engine is a worker and the process is exiting; such a
// worker should throw GuestThreadStop instead of returning to guest code.
[[nodiscard]] bool guest_worker_must_stop(ProcessContext& context);
// Whether the calling host thread unwinds GuestThreadStop: a DarwinThreads
// worker's entry catches it (GuestStopScope there). Elsewhere (an engine that
// a host or test thread drives) it would reach std::terminate.
[[nodiscard]] bool guest_stop_handled() noexcept;
struct GuestStopScope {
    GuestStopScope() noexcept;
    ~GuestStopScope();
    GuestStopScope(const GuestStopScope&) = delete;
    GuestStopScope& operator=(const GuestStopScope&) = delete;
    bool previous;
};
// For a blocking libSystem call that polls for process exit: true when the
// process is exiting, but a worker never sees it: it stops here
// (GuestThreadStop), as on Darwin, where exit ends every other thread without
// returning from its call. An error such as ECANCELED or EINTR instead reaches
// code that checks it (Chrome's message pump CHECKs kevent64's result). A
// thread that cannot unwind the stop gets the error, as before.
inline bool process_exiting(ProcessContext& context) {
    if (guest_stop_handled() && guest_worker_must_stop(context)) throw GuestThreadStop{};
    return context.requested_exit().has_value();
}

// Darwin ABI adapters over Transmute's existing shared-address-space workers.
class DarwinThreads {
public:
    explicit DarwinThreads(ProcessContext& context);
    ~DarwinThreads();
    DarwinThreads(const DarwinThreads&) = delete;
    DarwinThreads& operator=(const DarwinThreads&) = delete;
    void join_workers();
    void cleanup_thread(ThreadContext& thread);

    struct ForkHandler {
        std::uint64_t prepare{}, parent{}, child{};
    };
    enum class ForkPhase { prepare, parent, child };
    [[nodiscard]] std::vector<ForkHandler> fork_handlers() const;
    [[nodiscard]] static bool in_fork_handler() noexcept;
    void run_fork_handlers(transmute::ReferenceEngine& engine, std::span<const ForkHandler> handlers, ForkPhase phase);
    void resume_fork_child();

    // A fork child inherits these bytes at their original addresses. Only the
    // caller remains a live pthread, even when a guest pointer names a peer.
    struct ForkRange {
        std::uint64_t address{}, size{};
        bool stack{};
    };
    class ForkPeers {
    public:
        ForkPeers() noexcept;
        ~ForkPeers();
        ForkPeers(ForkPeers&&) noexcept;
        ForkPeers& operator=(ForkPeers&&) noexcept;
        [[nodiscard]] explicit operator bool() const noexcept;
        [[nodiscard]] std::span<const ForkRange> ranges() const noexcept;
        [[nodiscard]] std::uint32_t error() const noexcept { return *this ? 0 : error_; }
        [[nodiscard]] const char* reason() const noexcept { return *this ? "" : reason_; }
        // Check for lifecycle changes up to the end of capture. Destruction
        // also resumes every parked worker when capture throws.
        [[nodiscard]] bool release();
    private:
        friend class DarwinThreads;
        struct State;
        std::unique_ptr<State> state_;
        std::uint32_t error_{45};   // Darwin ENOTSUP
        const char* reason_{"process fork requires FX worker pause support"};
    };
    [[nodiscard]] ForkPeers park_for_fork();

private:
    friend class ForkSnapshot;
    static constexpr std::uint32_t max_fork_handlers = 1024;
    struct ForkKeys {
        static constexpr std::uint64_t first_dynamic = 256;
        std::uint64_t next{};
        std::map<std::uint64_t, std::uint64_t> destructors;
        std::vector<ForkHandler> handlers;
        std::uint32_t scheduling_policy{};
        std::uint64_t scheduling_param{};
    };
    ForkKeys fork_keys() const;
    std::uint64_t fork_caller_stack_size() const;
    void restore_fork_caller(std::uint64_t handle);
    void restore_fork_keys(ForkKeys keys, std::size_t active);
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace alchemy
