#pragma once

#include "alchemy/gui/install.hpp"

#include <optional>
#include <string_view>

// Direct host-Vulkan pass-through for macOS Vulkan / MoltenVK guests
// (@rpath/libMoltenVK.dylib, MoltenVK.framework/MoltenVK, libvulkan*.dylib,
// Vulkan.framework/Vulkan). Intercepts bundled/rpath MoltenVK before disk
// resolution and routes Vulkan calls directly to the host Vulkan driver
// (zero double-translation through Metal), bridging VK_EXT_metal_surface /
// VK_MVK_macos_surface to host::gpu::create_vulkan_surface.
namespace alchemy::vulkan {

inline constexpr std::string_view vulkan_library = "/Library/Frameworks/Vulkan.framework/Versions/A/Vulkan";

void install_vulkan(gui::InstallContext& context);

// Pure matcher exposed for unit testing (respects ALCHEMY_MOLTENVK_PASSTHROUGH
// and set_passthrough_enabled_for_testing).
[[nodiscard]] bool matches_vulkan_library(std::string_view path);

// Deterministic test seams (unit tests only).
void set_passthrough_enabled_for_testing(std::optional<bool> enabled);
void set_mock_loader_for_testing(void* vk_get_instance_proc_addr);

} // namespace alchemy::vulkan
