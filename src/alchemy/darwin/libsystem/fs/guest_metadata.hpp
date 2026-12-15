#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

namespace alchemy::libsystem {

// A host path with no guest chmod retains the provider's default permissions.
// An explicit mode of 0000 is meaningful and distinct from an absent mode.
[[nodiscard]] std::optional<std::uint32_t> explicit_mode(const std::filesystem::path& path);

// Directory immutability protects its own metadata and the names it
// contains. It does not recursively freeze the data of existing files.
[[nodiscard]] bool immutable_directory(const std::filesystem::path& path, bool follow = true);
[[nodiscard]] bool immutable_creation_parent(const std::filesystem::path& path);
void require_mutable_entry(const std::filesystem::path& path, bool removing = false);

} // namespace alchemy::libsystem
