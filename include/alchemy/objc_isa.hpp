#pragma once

#include <cstdint>

namespace alchemy::objc_isa {
// macOS arm64 packed isa without pointer authentication: 47-bit class pointer
// matching libswiftCore's SWIFT_ISA_MASK (0x00007ffffffffff8) with bit 0 as
// the nonpointer marker, bits 1-2 for association/weak flags, bit 55 for
// sidetable overflow, and bits 56-63 for the inline retain count.
inline constexpr std::uint64_t class_mask = 0x00007ffffffffff8ULL;
inline constexpr std::uint64_t magic_mask = 0x0000000000000001ULL;
inline constexpr std::uint64_t magic_value = 0x0000000000000001ULL;
inline constexpr std::uint64_t associated = 1ULL << 1, weak = 1ULL << 2, cxx_dtor = 0;
inline constexpr std::uint64_t side_rc = 1ULL << 55;
inline constexpr unsigned rc_shift = 56;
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
