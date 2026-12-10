// Extracts the best PNG icon from a macOS .app bundle's .icns resource and
// writes a host-native icon file (.ico on Windows, .png on Linux) under
// <root>/.alchemy/icons/. Pure C++20, zero OS headers.

#include "alchemy/alchemy_root.hpp"
#include "alchemy/bundle.hpp"
#include "alchemy/path.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alchemy {
namespace {

std::uint32_t read_be32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

void write_le16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xffU));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffU));
}

void write_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xffU));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xffU));
}

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (auto& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::optional<std::filesystem::path> locate_icns(const std::filesystem::path& bundle) {
    std::error_code ec;
    const auto resources = bundle / "Contents" / "Resources";
    if (!std::filesystem::is_directory(resources, ec)) return std::nullopt;
    try {
        const auto info = read_bundle_info(bundle);
        if (!info.icon_file.empty()) {
            const auto candidate = resources / utf8_path(info.icon_file);
            if (std::filesystem::is_regular_file(candidate, ec)) return candidate;
            if (!ascii_lower(info.icon_file).ends_with(".icns")) {
                const auto with_ext = resources / utf8_path(info.icon_file + ".icns");
                if (std::filesystem::is_regular_file(with_ext, ec)) return with_ext;
            }
        }
    } catch (const std::exception&) {
    }
    for (const auto& entry : std::filesystem::directory_iterator(resources, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (ascii_lower(entry.path().extension().generic_string()) == ".icns") return entry.path();
    }
    return std::nullopt;
}

struct PngCandidate {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t offset{};
    std::size_t size{};
};

bool parse_png_dimensions(const std::uint8_t* data, std::size_t size, std::uint32_t& width, std::uint32_t& height) noexcept {
    static constexpr std::array<std::uint8_t, 8> sig{0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    if (size < 24) return false;
    for (std::size_t i = 0; i < sig.size(); ++i) if (data[i] != sig[i]) return false;
    // First chunk after signature must be IHDR (length >= 13, type "IHDR").
    if (read_be32(data + 8) < 13) return false;
    if (data[12] != 'I' || data[13] != 'H' || data[14] != 'D' || data[15] != 'R') return false;
    width = read_be32(data + 16);
    height = read_be32(data + 20);
    return width > 0 && height > 0 && width <= 4096 && height <= 4096;
}

std::optional<std::vector<std::uint8_t>> extract_best_png(const std::vector<std::uint8_t>& icns, bool prefer_ico_256) {
    if (icns.size() < 8) return std::nullopt;
    if (icns[0] != 'i' || icns[1] != 'c' || icns[2] != 'n' || icns[3] != 's') return std::nullopt;
    const std::size_t total = std::min<std::size_t>(icns.size(), read_be32(icns.data() + 4));
    std::vector<PngCandidate> candidates;
    std::size_t pos = 8;
    while (pos + 8 <= total) {
        const std::uint32_t chunk_len = read_be32(icns.data() + pos + 4);
        if (chunk_len < 8 || chunk_len > total - pos) break;
        const std::size_t payload_off = pos + 8;
        const std::size_t payload_len = chunk_len - 8;
        std::uint32_t w = 0, h = 0;
        if (parse_png_dimensions(icns.data() + payload_off, payload_len, w, h)) {
            candidates.push_back({w, h, payload_off, payload_len});
        }
        pos += chunk_len;
    }
    if (candidates.empty()) return std::nullopt;
    const PngCandidate* best = nullptr;
    if (prefer_ico_256) {
        // Windows PNG-in-ICO encodes 256px cleanly (dimension byte 0). Prefer the largest <= 256px;
        // if every icon is larger (e.g. only 512/1024), fall back to the smallest available.
        for (const auto& c : candidates) {
            if (c.width <= 256 && c.height <= 256) {
                if (!best || c.width > best->width || (c.width == best->width && c.size > best->size)) best = &c;
            }
        }
        if (!best) {
            for (const auto& c : candidates) {
                if (!best || c.width < best->width) best = &c;
            }
        }
    } else {
        for (const auto& c : candidates) {
            if (!best || c.width > best->width || (c.width == best->width && c.size > best->size)) best = &c;
        }
    }
    return std::vector<std::uint8_t>(icns.begin() + static_cast<std::ptrdiff_t>(best->offset),
                                     icns.begin() + static_cast<std::ptrdiff_t>(best->offset + best->size));
}

} // namespace

std::optional<std::vector<std::uint8_t>> extract_bundle_icon_png(const std::filesystem::path& bundle) {
    const auto icns_path = locate_icns(bundle);
    if (!icns_path) return std::nullopt;
    std::ifstream input(*icns_path, std::ios::binary | std::ios::ate);
    if (!input) return std::nullopt;
    const auto length = input.tellg();
    if (length < 8 || length > 64 * 1024 * 1024) return std::nullopt;
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), length)) return std::nullopt;
    return extract_best_png(bytes, false);
}

std::optional<std::filesystem::path> extract_bundle_icon(const std::filesystem::path& bundle,
                                                         const std::filesystem::path& root) {
    const auto icns_path = locate_icns(bundle);
    if (!icns_path) return std::nullopt;
    std::ifstream input(*icns_path, std::ios::binary | std::ios::ate);
    if (!input) return std::nullopt;
    const auto length = input.tellg();
    if (length < 8 || length > 64 * 1024 * 1024) return std::nullopt;
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), length)) return std::nullopt;

#ifdef _WIN32
    constexpr bool write_ico = true;
#else
    constexpr bool write_ico = false;
#endif
    const auto png = extract_best_png(bytes, write_ico);
    if (!png || png->empty()) return std::nullopt;

    std::error_code ec;
    const auto icons_dir = root / ".alchemy" / "icons";
    std::filesystem::create_directories(icons_dir, ec);
    if (ec) return std::nullopt;

    const auto stem = bundle.stem();
    const auto out_path = icons_dir / std::filesystem::path(stem).concat(write_ico ? ".ico" : ".png");
    std::vector<std::uint8_t> output_bytes;
    if (write_ico) {
        std::uint32_t w = 0, h = 0;
        parse_png_dimensions(png->data(), png->size(), w, h);
        output_bytes.reserve(22 + png->size());
        write_le16(output_bytes, 0);   // reserved
        write_le16(output_bytes, 1);   // type = ICON
        write_le16(output_bytes, 1);   // count = 1
        output_bytes.push_back(w >= 256 ? 0 : static_cast<std::uint8_t>(w));
        output_bytes.push_back(h >= 256 ? 0 : static_cast<std::uint8_t>(h));
        output_bytes.push_back(0);     // color palette
        output_bytes.push_back(0);     // reserved
        write_le16(output_bytes, 1);   // color planes
        write_le16(output_bytes, 32);  // bits per pixel
        write_le32(output_bytes, static_cast<std::uint32_t>(png->size()));
        write_le32(output_bytes, 22);  // offset to PNG payload
        output_bytes.insert(output_bytes.end(), png->begin(), png->end());
    } else {
        output_bytes = *png;
    }

    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) return std::nullopt;
    out.write(reinterpret_cast<const char*>(output_bytes.data()), static_cast<std::streamsize>(output_bytes.size()));
    if (!out) return std::nullopt;
    return out_path;
}

} // namespace alchemy
