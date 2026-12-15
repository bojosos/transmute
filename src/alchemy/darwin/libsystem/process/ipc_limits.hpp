#pragma once

#include <cstdint>

namespace alchemy::ipc_limits {

// Keep sysconf and the read-only sysctl values tied to the backing pools.
// The POSIX named semaphore table has a separate name and slot limit.
inline constexpr std::uint32_t semaphore_value = 32767;
inline constexpr std::uint32_t semmni = 128, semmsl = 64, semmns = semmni * semmsl;
inline constexpr std::uint64_t shmmax = 4 * 1024 * 1024, shmmin = 1;
inline constexpr std::uint64_t shmmni = 32, shmseg = 8, shmall = 1024;

} // namespace alchemy::ipc_limits
