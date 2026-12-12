#pragma once

#include "alchemy/darwin/vision/segmentation.hpp"

#include <algorithm>
#include <array>

namespace vision_test {
// Draw HELLO in a small bitmap font. Each letter is a separate component.
inline alchemy::vision::Image text_image() {
    constexpr unsigned w = 320, h = 100;
    alchemy::vision::Image image{w, h, std::vector<std::uint8_t>(4 * w * h, 255)};
    constexpr std::array<unsigned, 7> glyphs[] = {
        {17, 17, 17, 31, 17, 17, 17}, {31, 16, 16, 30, 16, 16, 31}, {16, 16, 16, 16, 16, 16, 31},
        {16, 16, 16, 16, 16, 16, 31}, {31, 17, 17, 17, 17, 17, 31}
    };
    for (unsigned i = 0; i < 5; ++i)
        for (unsigned y = 0; y < 56; ++y)
            for (unsigned x = 0; x < 40; ++x)
                if (glyphs[i][y / 8] & (16U >> (x / 8)))
                    std::fill_n(image.bgra.begin() + 4 * ((y + 22) * w + 28 + 56 * i + x), 3, 0);
    return image;
}
} // namespace vision_test
