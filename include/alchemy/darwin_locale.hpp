#pragma once

#include "alchemy/process_context.hpp"

namespace alchemy {
// C/POSIX locale services and explicitly checked Darwin 32-bit wchar operations.
struct DarwinLocaleServices {
    // Opaque LP64 locale_t extent reported by Darwin's libc hooks
    // (Libc-1752.120.2 tests/libc_hooks_helper.h).
    static constexpr std::uint64_t guest_size = 1472;
    std::function<bool(std::uint64_t)> valid;
    std::function<bool()> utf8_ctype;
};
[[nodiscard]] DarwinLocaleServices install_darwin_locale(ProcessContext& context);
}
