#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace alchemy::host::ocr {

struct Line {
    std::string text;
    float left{}, top{}, right{}, bottom{}; // pixels, top-left origin
};

// Only installed recognizers. A successful recognition can have zero lines.
#ifdef ALCHEMY_WINRT_OCR
std::vector<std::string> languages();
std::optional<std::vector<Line>> recognize(std::span<const std::uint8_t> bgra, std::uint32_t width,
                                          std::uint32_t height, std::span<const std::string> preferred);
#else
inline std::vector<std::string> languages() { return {}; }
inline std::optional<std::vector<Line>> recognize(std::span<const std::uint8_t>, std::uint32_t,
                                                 std::uint32_t, std::span<const std::string>) { return std::nullopt; }
#endif

} // namespace alchemy::host::ocr
