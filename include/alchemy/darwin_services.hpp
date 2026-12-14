#pragma once

#include "alchemy/process_context.hpp"

#include <memory>

namespace alchemy {

class DarwinThreads;
class ObjcRuntime;

inline constexpr std::uint64_t darwin_arm64_page_size = 16384;

// Independently authored Darwin services. Host objects never enter guest memory.
class DarwinServices {
public:
    explicit DarwinServices(ProcessContext& context);
    ~DarwinServices();
    DarwinServices(const DarwinServices&) = delete;
    DarwinServices& operator=(const DarwinServices&) = delete;
    void install();
    // Called only for a fork continuation, before image loading and after
    // binding respectively. No guest code may run between these two steps.
    struct ForkLayout {
        std::vector<std::uint64_t> bases;
        std::optional<ProcessContext::ObjcTags> tags;
    };
    static ForkLayout prepare_fork(transmute::ReferenceEngine& engine, const ChildLaunch& launch);
    void restore_fork(const ChildLaunch& launch);
    // A forkpty child takes control only after the guest's atfork callbacks.
    void attach_fork_terminal();
    // Materialize the mutable environment after binding fixed guest addresses,
    // before guest initializers. A process fork restores its own copy instead.
    void initialize_environment();
    [[nodiscard]] bool handles_syscall(std::uint64_t number) const noexcept;
    [[nodiscard]] std::optional<std::uint32_t> supervisor_call(
        const transmute::SupervisorCall& call, transmute::CpuState& state,
        transmute::GuestMemory& memory);

private:
    friend class DarwinProviders;
    void bind_fork_state(DarwinThreads& threads, ObjcRuntime& objc);
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace alchemy
