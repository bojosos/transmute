#pragma once

#include "alchemy/process_context.hpp"

#include <functional>
#include <memory>
#include <utility>

namespace alchemy {

class DarwinThreads;
class ObjcRuntime;

inline constexpr std::uint64_t darwin_arm64_page_size = 16384;

// Register during provider installation. Several providers retain guest
// callbacks independently, and some are installed lazily. Each check must
// remain safe if the loader copies the hook across provider teardown.
inline void add_darwin_image_check(ProcessContext& context,
        std::function<bool(std::uint64_t, std::uint64_t)> check) {
    auto& references = context.darwin_references_image;
    references = [previous = references, check = std::move(check)](std::uint64_t begin, std::uint64_t end) {
        return (previous && previous(begin, end)) || check(begin, end);
    };
}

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
    void install_image_check();
    class Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace alchemy
