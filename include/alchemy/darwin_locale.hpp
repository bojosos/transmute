#pragma once

#include "alchemy/process_context.hpp"

namespace alchemy {
// C/POSIX locale services and explicitly checked Darwin 32-bit wchar operations.
struct DarwinLocaleServices {
    std::function<bool(std::uint64_t)> valid;
    std::function<bool()> utf8_ctype;
};
[[nodiscard]] DarwinLocaleServices install_darwin_locale(ProcessContext& context);
}
