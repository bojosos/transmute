#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace alchemy::libsystem {

// Whether the complete byte sequence is well-formed UTF-8. Embedded NUL is valid.
inline bool valid_utf8(std::string_view text) {
    for (std::size_t index = 0; index < text.size();) {
        const auto lead = static_cast<unsigned char>(text[index]);
        const std::size_t length = lead < 0x80 ? 1 : (lead >> 5) == 6 ? 2 : (lead >> 4) == 14 ? 3 : (lead >> 3) == 30 ? 4 : 0;
        if (!length || length > text.size() - index) return false;
        std::uint32_t value = length == 1 ? lead : lead & (0x7fU >> length);
        for (std::size_t next = 1; next < length; ++next) {
            const auto byte = static_cast<unsigned char>(text[index + next]);
            if ((byte >> 6) != 2) return false;
            value = (value << 6) | (byte & 0x3fU);
        }
        constexpr std::uint32_t smallest[] = {0, 0, 0x80, 0x800, 0x10000};
        if (value < smallest[length] || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return false;
        index += length;
    }
    return true;
}

} // namespace alchemy::libsystem
