#include "alchemy/darwin/coreservices/install.hpp"

#include "alchemy/gui/install.hpp"
#include "alchemy/gui/value_kit_installers.hpp"
#include "alchemy/darwin/kit/completion/data/providers.hpp"
#include "alchemy/darwin/kit/export_fill/export_fill.hpp"

// CoreServices' install entries (install.hpp), each the files of one old
// aggregator position, in their old order.
namespace alchemy::gui {

void install_coreservices_collation_and_types(InstallContext& context) {
    export_fill::Provider provider(context.process);
    export_fill::install_coreservices(provider, context.objc, context.cf);
}

void install_coreservices_uttypes(support_kit::Support& support) { completion_kit::data::install_uttypes(support); }

void install_coreservices_system_services(values::KitProvider& frameworks) { frameworks.install_services(); }

} // namespace alchemy::gui
