#pragma once

#include "alchemy/process_context.hpp"

#include <cstdint>
#include <map>
#include <mutex>

namespace alchemy::export_fill {

// Each guest thread gets separate storage for a provider's result or
// temporary argument. A later guest call can still use the stored address.
class ThreadBuffers {
public:
    ThreadBuffers(ProcessContext& process, std::uint64_t size) : process_(process), size_(size) {}
    std::uint64_t get() {
        const auto thread = process_.current_thread();
        const auto identity = thread ? thread->identity : 0;
        std::lock_guard lock(mutex_);
        auto& address = buffers_[identity];
        if (!address) address = process_.allocate_guest(size_);
        return address;
    }
private:
    ProcessContext& process_;
    std::uint64_t size_;
    std::mutex mutex_;
    std::map<std::uint64_t, std::uint64_t> buffers_;
};

} // namespace alchemy::export_fill
