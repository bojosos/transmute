#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace alchemy::libsystem {

// Darwin 1.1A LC_COLLATE. This reader handles two forward passes, with
// independent character substitutions and multi-character collating elements.
// The file uses network byte order, including for its 32-bit wide strings.
class LegacyCollation {
    using Weights = std::array<std::int32_t, 2>;
    using Expansion = std::map<char32_t, std::u32string>;
    std::array<Weights, 256> bytes_{};
    std::map<char32_t, Weights> large_;
    std::array<Expansion, 2> substitutions_;
    std::map<std::u32string, Weights, std::less<>> chains_;
    Weights undefined_{};
    std::size_t longest_{1};

    bool parse(std::span<const std::uint8_t> data) {
        constexpr std::size_t fixed = 38 + 256 * 8;
        if (data.size() < fixed ||
            std::string_view(reinterpret_cast<const char*>(data.data()), 10) != std::string_view("1.1A\n\0\0\0\0\0", 10) ||
            data[10] != 1 || data[11] != 1 || data[12] || (data[13] & 15) != 2) return false;
        const auto limit = static_cast<std::size_t>(data[13] >> 4);
        auto word = [&](std::size_t at) {
            std::uint32_t value{};
            for (unsigned i = 0; i < 4; ++i) value = (value << 8) | data[at + i];
            return value;
        };
        auto weights = [&](std::size_t at) -> Weights {
            return {std::bit_cast<std::int32_t>(word(at)), std::bit_cast<std::int32_t>(word(at + 4))};
        };
        // Check the entire layout in 64 bits before walking any variable records.
        const std::uint64_t substitutions = std::uint64_t{word(22)} + word(26);
        const std::uint64_t chains = word(30), large = word(34);
        if (limit > 10 || (chains && limit < 2) ||
            fixed + substitutions * 44 + chains * 48 + large * 12 != data.size()) return false;
        undefined_ = weights(14);
        for (std::size_t i = 0; i < bytes_.size(); ++i) bytes_[i] = weights(38 + i * 8);
        auto scalar = [](char32_t c) { return c && c <= 0x10ffff && !(c >= 0xd800 && c <= 0xdfff); };
        auto sequence = [&](std::size_t at, std::u32string& out) {
            for (std::size_t i = 0; i < 10; ++i) {
                const auto c = static_cast<char32_t>(word(at + 4 * i));
                if (!c) return true;
                if (!scalar(c)) return false;
                out.push_back(c);
            }
            return false;
        };
        std::size_t at = fixed;
        for (std::size_t level = 0; level < 2; ++level) {
            const auto count = word(22 + level * 4);
            for (std::uint32_t i = 0; i < count; ++i, at += 44) {
                const auto c = static_cast<char32_t>(word(at));
                std::u32string text;
                if (!scalar(c) || !sequence(at + 4, text) || !substitutions_[level].emplace(c, text).second)
                    return false;
            }
        }
        for (std::uint64_t i = 0; i < chains; ++i, at += 48) {
            std::u32string text;
            if (!sequence(at, text) || text.size() < 2 || text.size() > limit ||
                !chains_.emplace(text, weights(at + 40)).second) return false;
            if (text.size() > longest_) longest_ = text.size();
        }
        for (std::uint64_t i = 0; i < large; ++i, at += 12) {
            const auto c = static_cast<char32_t>(word(at));
            if (!scalar(c) || c < 256 || !large_.emplace(c, weights(at + 4)).second) return false;
        }
        return true;
    }

    struct Element { std::size_t length; std::uint32_t weight; };
    Element next(std::u32string_view input, std::size_t level) const {
        // A chain can participate in one pass but not the other.
        for (auto size = std::min(longest_, input.size()); size > 1; --size) {
            const auto it = chains_.find(input.substr(0, size));
            if (it != chains_.end() && it->second[level] >= 0)
                return {size, static_cast<std::uint32_t>(it->second[level])};
        }
        const auto c = input.front();
        std::int32_t weight = -1;
        if (c < 256) weight = bytes_[c][level];
        else if (const auto it = large_.find(c); it != large_.end()) weight = it->second[level];
        if (weight >= 0) return {1, static_cast<std::uint32_t>(weight)};
        const auto fallback = undefined_[level];
        return {1, fallback < 0 ? c - static_cast<std::uint32_t>(fallback) : static_cast<std::uint32_t>(fallback)};
    }

public:
    static std::shared_ptr<const LegacyCollation> load(const std::filesystem::path& path) {
        std::error_code error;
        if (!std::filesystem::is_regular_file(path, error)) return {};
        const auto size = std::filesystem::file_size(path, error);
        if (error || size > 1024 * 1024 || !size) return {};
        std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
        std::ifstream file(path, std::ios::binary);
        if (!file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size)) ||
            file.peek() != std::char_traits<char>::eof()) return {};
        auto table = std::make_shared<LegacyCollation>();
        if (!table->parse(data)) return {};
        return table;
    }

    std::size_t longest() const { return longest_; }
    // The lookup SPI has room for only one pair of weights.
    std::array<std::uint32_t, 3> lookup(std::u32string_view input) const {
        if (input.empty()) return {};
        if (substitutions_[0].contains(input.front()) || substitutions_[1].contains(input.front()))
            return {0, UINT32_MAX, UINT32_MAX};
        const auto first = next(input, 0), second = next(input, 1);
        if (first.length != second.length) return {0, UINT32_MAX, UINT32_MAX};
        return {static_cast<std::uint32_t>(first.length), first.weight, second.weight};
    }

    std::optional<std::string> sort_key(std::u32string_view text) const {
        std::string key;
        std::u32string expanded;
        for (std::size_t level = 0; level < 2; ++level) {
            if (level) key.push_back('\1');
            auto input = text;
            const auto& substitutions = substitutions_[level];
            if (!substitutions.empty()) {
                expanded.clear();
                for (auto c : text) {
                    if (const auto it = substitutions.find(c); it != substitutions.end()) expanded.append(it->second);
                    else expanded.push_back(c);
                    if (expanded.size() > 1024 * 1024) return std::nullopt;
                }
                input = expanded;
            }
            while (!input.empty()) {
                const auto [used, weight] = next(input, level);
                input.remove_prefix(used);
                if (!weight) continue;
                // Fixed-width digits preserve numeric order and leave 0 and
                // 1 available for the C terminator and the level separator.
                for (int shift = 28; shift >= 0; shift -= 7)
                    key.push_back(static_cast<char>(2 + ((weight >> shift) & 127)));
            }
        }
        if (key.size() == 1) key.clear();
        return key;
    }
};

} // namespace alchemy::libsystem
