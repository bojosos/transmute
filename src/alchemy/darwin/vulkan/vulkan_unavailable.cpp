#include "alchemy/darwin/vulkan/install.hpp"

namespace alchemy::vulkan {

bool matches_vulkan_library(std::string_view) { return false; }
void set_passthrough_enabled_for_testing(std::optional<bool>) {}
void set_mock_loader_for_testing(void*) {}
void install_vulkan(gui::InstallContext&) {}

} // namespace alchemy::vulkan
