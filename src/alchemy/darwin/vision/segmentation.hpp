#pragma once

#include <cstdint>
#include <vector>

namespace alchemy::vision {

struct Image {
    std::uint32_t width{}, height{};
    std::vector<std::uint8_t> bgra; // compact, top row first
};

struct Mask {
    std::uint32_t width{}, height{};
    unsigned instances{};
    std::vector<std::uint8_t> labels; // 0 is background
};

// For subjects on a contrasting, approximately uniform background.
Mask segment(const Image& image);

} // namespace alchemy::vision
