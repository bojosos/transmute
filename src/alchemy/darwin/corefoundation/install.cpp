#include "alchemy/darwin/corefoundation/install.hpp"

#include "alchemy/darwin/corefoundation/cf_allocators.hpp"

#include "alchemy/gui/install.hpp"
#include "alchemy/gui/value_kit_installers.hpp"
#include "alchemy/darwin/kit/fwgaps/fwgaps.hpp"
#include "alchemy/darwin/kit/completion/runtime/common.hpp"
#include "alchemy/darwin/kit/export_fill/export_fill.hpp"

// CoreFoundation's install entries (install.hpp), each the files of one old
// aggregator position, in their old order.
namespace alchemy::gui {

namespace fill {
void install_cf_collections(InstallContext& context);   // cf_collections.cpp
void install_cf_urls(InstallContext& context);          // cf_urls.cpp
void install_cf_plugins(InstallContext& context);       // cf_plugin.cpp
} // namespace fill

void install_corefoundation_additions(InstallContext& context) {
    export_fill::Provider provider(context.process);
    export_fill::install_cf_extra(provider, context.objc, context.cf);
    export_fill::install_cf_system(provider, context.cf);
    export_fill::install_cf_preferences(provider, context.objc, context.cf);
    export_fill::install_cf_locale(provider, context.objc, context.cf);
}

void install_corefoundation_file_descriptors(support_kit::Support& support) {
    completion_kit::install_cf_extras(support);
    cf_allocators::install(support);
}

void install_corefoundation_sets_and_charsets(InstallContext& context) {
    fill::install_cf_gaps(context);
    fill::install_character_sets(context);
    fill::install_cf_collections(context);
    fill::install_cf_urls(context);
    fill::install_cf_plugins(context);
}

void install_corefoundation_string_clusters(values::KitProvider& frameworks) { frameworks.install_foundation(); }

} // namespace alchemy::gui
