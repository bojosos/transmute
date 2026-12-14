#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

namespace alchemy::libsystem {

// A host path with no guest chmod retains the provider's default permissions.
// An explicit mode of 0000 is meaningful and distinct from an absent mode.
[[nodiscard]] std::optional<std::uint32_t> explicit_mode(const std::filesystem::path& path);

} // namespace alchemy::libsystem
