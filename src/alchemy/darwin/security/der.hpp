#pragma once

// Host-only ASN.1 DER, Base64 and hex helpers shared by the Security and
// networking providers (defined in bridge.cpp). Splitting these out of
// bridge.hpp keeps callers that only encode/decode bytes independent of
// ProcessContext, ObjcRuntime and CoreFoundation.

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace alchemy::gui::security {

using Bytes = std::vector<std::uint8_t>;

namespace der {
struct Node {
    std::uint8_t tag{};
    std::span<const std::uint8_t> value;      // contents
    std::span<const std::uint8_t> whole;      // tag + length + contents
};
// Parses one element at the start of `input`; nullopt when malformed.
[[nodiscard]] std::optional<Node> read(std::span<const std::uint8_t> input);
// The children of a constructed element; nullopt when malformed.
[[nodiscard]] std::optional<std::vector<Node>> children(const Node& node);
// Minimal-length unsigned big-endian integer contents (leading zeros stripped).
[[nodiscard]] Bytes unsigned_integer(std::span<const std::uint8_t> value);
// Encoders.
[[nodiscard]] Bytes encode(std::uint8_t tag, std::span<const std::uint8_t> contents);
[[nodiscard]] Bytes integer(std::span<const std::uint8_t> big_endian_unsigned);
[[nodiscard]] Bytes sequence(std::initializer_list<Bytes> parts);
[[nodiscard]] Bytes sequence(const std::vector<Bytes>& parts);
[[nodiscard]] std::string oid(std::span<const std::uint8_t> value);   // dotted form
} // namespace der

[[nodiscard]] std::string base64_encode(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::optional<Bytes> base64_decode(std::string_view text);
[[nodiscard]] std::string hex(std::span<const std::uint8_t> bytes);

} // namespace alchemy::gui::security
