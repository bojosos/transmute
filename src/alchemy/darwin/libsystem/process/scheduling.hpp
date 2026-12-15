#pragma once

#include <cstdint>

namespace alchemy::pthread_sched {

// Alchemy's private fields in the guest's 64-byte pthread_attr_t. Keep the
// presence bit separate so every signed priority and quantum round-trips.
constexpr std::uint64_t attr_magic = 0x5448524441545452ULL;
constexpr std::uint64_t attr_param = 32, attr_policy = 40, attr_schedset = 44, attr_inherit = 48;
constexpr std::uint64_t attr_qos = 52, attr_relative = 56, attr_guard = 60;

constexpr std::uint32_t other = 1, rr = 2, fifo = 4;
constexpr bool valid_policy(std::uint32_t policy) {
    return policy == other || policy == rr || policy == fifo;
}

// Darwin libpthread reports HOST_PRIORITY_INFO.user_priority +/- 16.
// XNU validates a live policy change against MINPRI..MAXPRI instead.
constexpr std::uint32_t default_priority = 31, max_kernel_priority = 127;
struct Scheduling {
    std::uint32_t policy{other};
    // Darwin sched_param is two little-endian 32-bit words. Its second
    // word is opaque to clients and defaults to a quantum of 10.
    std::uint64_t param{(10ULL << 32) | default_priority};
};

} // namespace alchemy::pthread_sched
