#include "alchemy/darwin/kit/completion/completion_kit.hpp"
#include "alchemy/darwin/libsystem/install.hpp"
#include "alchemy/darwin/foundation/install.hpp"

// install_completion_kit and the module's diagnostics.
namespace alchemy::gui::completion_kit {

void fail(std::string_view why) { throw std::runtime_error("Alchemy completion kit: " + std::string(why)); }
void unsupported(std::string_view what) { throw std::runtime_error("unsupported: Alchemy completion kit: " + std::string(what)); }

} // namespace alchemy::gui::completion_kit

namespace alchemy::gui {

void install_completion_kit(InstallContext& context) {
    using namespace completion_kit;
    const auto shared = support_kit::ensure_support(context);
    install_foundation_distributed_notifications(*shared);
    alchemy::libsystem::install_os_log(*shared);
    install_audio(*shared);
    install_foundation_values_and_formats(*shared);
    install_disk_arbitration(*shared);   // darwin/diskarbitration/sessions.cpp
    install_media_timing(*shared);
    install_animator(*shared);
    install_foundation_archives_and_data_files(*shared);
    install_group_data(*shared);
    install_group_runtime(*shared);
    install_group_controls(*shared);
    install_group_windows(*shared);
    install_group_media(*shared);
    install_group_graphics(*shared);
}

} // namespace alchemy::gui
