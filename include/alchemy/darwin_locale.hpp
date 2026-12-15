#pragma once

#include "alchemy/process_context.hpp"

#include <array>

namespace alchemy {
// C/POSIX locale services and explicitly checked Darwin 32-bit wchar operations.
struct DarwinLocaleServices {
    // The numeric values are also recorded by the process-fork FILE snapshot.
    enum class Encoding : std::uint8_t { single_byte, utf8, euc_cn, euc_kr, euc_jp };
    // A stream accumulates a character's bytes most significant first.
    // No valid incomplete character begins with a zero byte.
    static constexpr std::uint32_t invalid = UINT32_MAX, incomplete = UINT32_MAX - 1;
    [[nodiscard]] static std::uint32_t decode_bytes(Encoding, std::uint32_t packed) noexcept;
    // Returns the number of encoded bytes, or zero for an invalid wchar_t.
    [[nodiscard]] static std::size_t encode_bytes(Encoding, std::uint32_t, std::array<std::uint8_t, 4>&) noexcept;
    // Opaque LP64 locale_t extent reported by Darwin's libc hooks
    // (Libc-1752.120.2 tests/libc_hooks_helper.h).
    static constexpr std::uint64_t guest_size = 1472;
    std::function<bool(std::uint64_t)> valid;
    std::function<bool()> utf8_ctype;
    // The guest object read by libc, including when uselocale(0) reports
    // LC_GLOBAL_LOCALE instead of a dereferenceable locale_t.
    std::function<std::uint64_t()> current;
    std::function<Encoding()> current_encoding;
};
[[nodiscard]] DarwinLocaleServices install_darwin_locale(ProcessContext& context);
}
