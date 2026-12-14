#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

namespace alchemy {

// Mutable flags belong to an open file description, shared by dup aliases.
// Only an exported description needs a shared-memory slot. Publication is
// one way: local writers race the publishing CAS, then use the mapped word.
class OpenFileStatus {
public:
    explicit OpenFileStatus(std::uint32_t bits = 0) noexcept : local_(bits & mask) {}

    [[nodiscard]] std::uint32_t load() const noexcept {
        const auto bits = local_.load(std::memory_order_acquire);
        if (bits != published) return bits;
        return std::atomic_ref(*word_).load(std::memory_order_relaxed) & mask;
    }

    void store(std::uint32_t bits) noexcept { update(mask, bits & mask); }
    void set_nonblocking(bool enabled) noexcept { update(4, enabled ? 4u : 0u); }
    [[nodiscard]] std::uint64_t section_handle() const noexcept;

private:
    friend class OpenFileStatusTransport;
    struct Page;
    static constexpr std::uint32_t mask = 4 | 8; // O_NONBLOCK, O_APPEND
    static constexpr std::uint32_t published = 0x80000000u;
    static_assert(std::atomic_ref<std::uint32_t>::is_always_lock_free);

    std::atomic<std::uint32_t> local_;
    std::uint32_t slot_{};
    std::uint32_t* word_{};
    std::shared_ptr<Page> page_;

    void update(std::uint32_t change, std::uint32_t bits) noexcept {
        auto current = local_.load(std::memory_order_acquire);
        while (current != published) {
            if (local_.compare_exchange_weak(current, (current & ~change) | bits,
                                             std::memory_order_acq_rel, std::memory_order_acquire)) return;
        }
        std::atomic_ref shared(*word_);
        if (change == mask) shared.store(bits, std::memory_order_relaxed);
        else if (bits) shared.fetch_or(change, std::memory_order_relaxed);
        else shared.fetch_and(~change, std::memory_order_relaxed);
    }
};

} // namespace alchemy
