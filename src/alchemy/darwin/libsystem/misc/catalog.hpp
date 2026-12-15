#pragma once

// Darwin's v1 message catalogs use big-endian integers and four-byte
// alignment even on LP64. Set and data positions are absolute file offsets,
// while each message position is relative to that set's string area.
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace alchemy::libsystem::catalog {

using Messages = std::map<std::uint32_t, std::string>;
using Sets = std::map<std::uint32_t, Messages>;
inline constexpr std::string_view magic = "*nazgul*";
inline constexpr std::size_t header_size = 32, set_size = 40, message_size = 16;
inline constexpr std::size_t byte_limit = 16 * 1024 * 1024, entry_limit = 262144;

inline std::optional<Sets> decode(std::string_view file) {
    if (file.size() < header_size || file.size() > byte_limit || !file.starts_with(magic)) return {};
    const auto contains = [&](std::uint64_t at, std::uint64_t size) {
        return at >= header_size && at <= file.size() && size <= file.size() - at;
    };
    const auto number = [&](std::size_t at, unsigned bytes = 4) {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < bytes; ++i) value = (value << 8) | static_cast<unsigned char>(file[at + i]);
        return value;
    };
    const auto count = number(20);
    if (number(8) != 1 || !count || count > file.size() / set_size) return {};
    Sets sets;
    std::set<std::uint64_t> visited;
    std::size_t remaining = entry_limit, text_budget = byte_limit;
    auto next = number(24, 8);
    while (sets.size() < count) {
        const auto at = next;
        if (!contains(at, set_size) || !remaining || !visited.insert(at).second) return {};
        --remaining;
        next = number(at + 4, 8);
        if (number(at + 36)) continue; // a retired record in the linked list
        const auto id = number(at), data = number(at + 20, 8), length = number(at + 28);
        const auto entries = number(at + 32);
        auto cursor = number(at + 12, 8);
        if (!id || id > INT32_MAX || (!sets.empty() && id <= sets.rbegin()->first) ||
            entries > remaining || (entries && !contains(data, length))) return {};
        auto& messages = sets[static_cast<std::uint32_t>(id)];
        if (!entries) continue;
        const auto strings = file.substr(data, length);
        while (messages.size() < entries) {
            if (!remaining || !contains(cursor, message_size)) return {};
            --remaining;
            const auto record = cursor;
            cursor += message_size;
            if (number(record + 12)) continue;
            const auto key = number(record), offset = number(record + 4, 8);
            if (!key || key > INT32_MAX || (!messages.empty() && key <= messages.rbegin()->first) ||
                offset >= length) return {};
            const auto end = strings.find('\0', offset);
            if (end == std::string_view::npos || end - offset >= text_budget) return {};
            text_budget -= end - offset + 1;
            messages.emplace(static_cast<std::uint32_t>(key), strings.substr(offset, end - offset));
        }
    }
    return sets;
}

inline std::optional<std::string> encode(const Sets& sets) {
    if (sets.empty() || sets.size() > entry_limit) return {};
    std::string file(header_size, '\0');
    file.replace(0, magic.size(), magic);
    const auto put = [&](std::size_t at, std::uint64_t value, unsigned bytes = 4) {
        while (bytes) {
            file[at + --bytes] = static_cast<char>(value & 255);
            value >>= 8;
        }
    };
    put(8, 1);
    put(20, sets.size());
    std::size_t link = 24, remaining = entry_limit - sets.size();
    for (const auto& [id, messages] : sets) {
        if (messages.size() > remaining) return {};
        remaining -= messages.size();
        const auto start = file.size(), data = start + set_size;
        if (data > byte_limit) return {};
        file.resize(data);
        put(link, start, 8);
        link = start + 4;
        put(start, id);
        put(start + 20, data, 8);
        put(start + 32, messages.size());
        for (const auto& [key, text] : messages) {
            if (text.size() >= byte_limit - file.size()) return {};
            file += text;
            file += '\0';
        }
        put(start + 12, file.size(), 8);
        put(start + 28, file.size() - data);
        if (messages.size() > (byte_limit - file.size()) / message_size) return {};
        std::size_t relative = 0;
        for (const auto& [key, text] : messages) {
            const auto record = file.size();
            file.resize(record + message_size);
            put(record, key);
            put(record + 4, relative, 8);
            relative += text.size() + 1;
        }
    }
    return file;
}

} // namespace alchemy::libsystem::catalog
