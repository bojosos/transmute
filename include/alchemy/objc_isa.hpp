#pragma once

#include <cstdint>

namespace alchemy::objc_isa {
// macOS arm64, without pointer authentication. Only the class address has
// to fit in the low 36 bits. The object can reside anywhere in guest memory.
inline constexpr std::uint64_t class_mask = 0x0000000ffffffff8ULL;
inline constexpr std::uint64_t magic_mask = 0x000003f000000001ULL;
inline constexpr std::uint64_t magic_value = 0x000001a000000001ULL;
inline constexpr std::uint64_t associated = 1ULL << 1, cxx_dtor = 1ULL << 2;
inline constexpr std::uint64_t weak = 1ULL << 42, side_rc = 1ULL << 44;
inline constexpr unsigned rc_shift = 45;
inline constexpr std::uint64_t rc_one = 1ULL << rc_shift, rc_half = 1ULL << (63 - rc_shift);

[[nodiscard]] constexpr bool can_encode(std::uint64_t address) {
    return address && !(address & ~class_mask);
}
[[nodiscard]] constexpr bool is_packed(std::uint64_t word) {
    return (word & magic_mask) == magic_value;
}
[[nodiscard]] constexpr std::uint64_t decode(std::uint64_t word) {
    return is_packed(word) ? word & class_mask : word;
}

// ObjectRecord owns the total. Spill half the inline range on overflow,
// borrowing it back only when a release crosses the current spill boundary.
[[nodiscard]] constexpr std::uint64_t with_count(std::uint64_t word, std::uint64_t total,
                                                 std::uint64_t spilled = 0) {
    if (total < spilled) spilled = total & ~(rc_half - 1);
    auto count = total - spilled;
    if (count >= 2 * rc_half) count = rc_half + (count & (rc_half - 1));
    return (word & (side_rc - 1)) | (total != count ? side_rc : 0) | (count << rc_shift);
}
} // namespace alchemy::objc_isa
