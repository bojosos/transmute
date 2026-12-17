#include "alchemy/gui/install.hpp"

#include "alchemy/deferred_frameworks.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/macho.hpp"
#include "alchemy/objc_runtime.hpp"
#include "alchemy/process_context.hpp"
#include "alchemy/gui/fill_provider.hpp"
#include "alchemy/gui/value_provider.hpp"
#include "alchemy/perf.hpp"
#include "alchemy/registration_audit.hpp"
#include "alchemy/darwin/compression/install.hpp"
#include "alchemy/darwin/avfaudio/install.hpp"
#include "alchemy/darwin/accessibility/install.hpp"
#include "alchemy/darwin/authenticationservices/install.hpp"
#include "alchemy/darwin/corehaptics/install.hpp"
#include "alchemy/darwin/coreml/install.hpp"
#include "alchemy/darwin/coremediaio/install.hpp"
#include "alchemy/darwin/cryptotokenkit/install.hpp"
#include "alchemy/darwin/localauthenticationembeddedui/install.hpp"
#include "alchemy/darwin/mediaplayer/install.hpp"
#include "alchemy/darwin/metalfx/install.hpp"
#include "alchemy/darwin/opengl/install.hpp"
#include "alchemy/darwin/openal/openal.hpp"
#include "alchemy/darwin/safariservices/install.hpp"
#include "alchemy/darwin/addressbook/install.hpp"
#include "alchemy/darwin/usernotifications/install.hpp"
#include "alchemy/darwin/vision/install.hpp"
#include "alchemy/darwin/vulkan/install.hpp"
#include "alchemy/darwin/screencapturekit/install.hpp"
#include "alchemy/darwin/skylight/install.hpp"
#include "alchemy/darwin/quicklookui/install.hpp"
#include "alchemy/darwin/quicklookthumbnailing/install.hpp"
#include "alchemy/darwin/colorsync/profiles.hpp"
#include "alchemy/darwin/storekit/install.hpp"
#include "alchemy/darwin/coredata/install.hpp"
#include "alchemy/darwin/systemextensions/install.hpp"
#include "alchemy/darwin/corefoundation/install.hpp"
#include "alchemy/darwin/coreservices/install.hpp"
#include "alchemy/darwin/dispatch/install.hpp"
#include "alchemy/darwin/foundation/install.hpp"
#include "alchemy/darwin/accelerate/install.hpp"
#include "alchemy/darwin/applicationservices/install.hpp"
#include "alchemy/darwin/diskarbitration/install.hpp"
#include "alchemy/darwin/iokit/install.hpp"
#include "alchemy/darwin/libsystem/install.hpp"
#include "alchemy/darwin/security/install.hpp"

#include <stdexcept>
#include <string_view>

// GUI provider registration for alchemy-fx (ALCHEMY_WITH_GUI). The order is
// part of the contract; see include/alchemy/gui/install.hpp.
namespace alchemy {
namespace {

struct Installer {
    const char* name; // the owner the registration audit reports
    void (*install)(gui::InstallContext&);
    bool command_line = false;
};

// One row per installer, in installation order.
constexpr Installer installers[] = {
    {"install_runloop", gui::install_runloop},
    {"install_windowserver", gui::install_windowserver},
    {"install_appkit_gui", gui::install_appkit_gui},
    {"install_quartzcore", gui::install_quartzcore},
    {"install_metal_gui", gui::install_metal_gui},
    {"install_opengl", opengl::install_opengl},      // OpenGL.framework over host::gl (darwin/opengl/)
    {"install_openal_gui", openal::install_openal_gui}, // OpenAL over the default output device (darwin/openal/)
    {"install_system_configuration", gui::install_system_configuration, true},
    {"install_quartz2d", gui::install_quartz2d},
    {"install_security", gui::install_security, true},     // also owns libSystem CommonCrypto
    {"install_network", gui::install_network},
    // The former gap-fill group, row by row in its order. Every
    // row fills gaps only (export_fill::Provider never replaces an export).
    // (install_gss is part of install_security now.)
    {"install_zlib", compression::install_zlib, true},
    {"install_libsystem_gaps", libsystem::install_libsystem_gaps, true},
    {"install_security_common_cryptor", gui::install_security_common_cryptor, true},
    // The former install_framework_gaps (a renderer plug-in's non-drawing framework
    // symbols), one row per framework in its order:
    {"install_applicationservices", applicationservices::install_applicationservices},
    {"install_diskarbitration", diskarbitration::install_diskarbitration},
    {"install_coreservices_carbon_core", gui::install_coreservices_carbon_core, true},
    {"install_corefoundation_time_zones_and_uuids", gui::install_corefoundation_time_zones_and_uuids, true},
    {"install_foundation_file_attribute_keys", gui::install_foundation_file_attribute_keys},
    {"install_accelerate_bnns", accelerate::install_accelerate_bnns},
    {"install_iokit_registry", iokit::install_iokit_registry},   // owner: r3
    {"install_corefoundation_additions", gui::install_corefoundation_additions, true},
    {"install_foundation_value_classes", gui::install_foundation_value_classes},
    {"install_coreservices_collation_and_types", gui::install_coreservices_collation_and_types, true},
    {"install_libsystem_services", libsystem::install_libsystem_services, true}, // defines _mach_vm_region before fill::install_machsys aliases _vm_region_64
    {"install_dispatch_data", dispatch::install_dispatch_data},
    {"install_support_kit", gui::install_support_kit},     // its gap fillers never shadow another provider
    {"install_completion_kit", gui::install_completion_kit}, // completes classes the providers above declare (NSThread, ...)
    {"install_mach", libsystem::install_mach, true}, // Mach IPC and notify(3)
    // Strict-mode frameworks (fill-only, so they run after every provider above):
    // the identities and exports Qt WebEngine links, so a renderer plug-in's images bind
    // without ALCHEMY_PROBE_MISSING.
    {"fill::install_machsys", gui::fill::install_machsys, true},
    {"fill::install_fwgaps", gui::fill::install_fwgaps},
    {"fill::install_media", gui::fill::install_media},
    {"fill::install_devices", gui::fill::install_devices},
    {"fill::install_printing", gui::fill::install_printing},
    {"fill::install_libsystem_leftovers", gui::fill::install_libsystem_leftovers, true},
    // Frameworks with no host service, each answering the documented
    // "unavailable" way (their READMEs; fill-only, through values::Provider):
    {"install_avfaudio", avfaudio::install_avfaudio},
    {"install_accessibility", accessibility::install_accessibility},
    {"install_authenticationservices", authenticationservices::install_authenticationservices},
    {"install_corehaptics", corehaptics::install_corehaptics},
    {"install_coreml", coreml::install_coreml},
    {"install_coremediaio", coremediaio::install_coremediaio},
    {"install_cryptotokenkit", cryptotokenkit::install_cryptotokenkit},
    {"install_localauthenticationembeddedui", localauthenticationembeddedui::install_localauthenticationembeddedui},
    {"install_mediaplayer", mediaplayer::install_mediaplayer},
    {"install_metalfx", metalfx::install_metalfx},
    {"install_safariservices", safariservices::install_safariservices},
    {"install_addressbook", addressbook::install_addressbook},
    {"install_usernotifications", usernotifications::install_usernotifications},
    {"install_vision", vision::install_vision},
    {"install_vulkan", vulkan::install_vulkan},
    {"install_screencapturekit", screencapturekit::install_screencapturekit},
    {"install_skylight", skylight::install_skylight},
    {"install_quicklookui", quicklookui::install_quicklookui},
    {"install_quicklookthumbnailing", quicklookthumbnailing::install_quicklookthumbnailing},
    {"install_colorsync_profiles", colorsync::install_colorsync_profiles},
    {"install_storekit", storekit::install_storekit},
    {"install_coredata", coredata::install_coredata},
    {"install_systemextensions", systemextensions::install_systemextensions},
    {"install_foundation_legacy_classes", gui::install_foundation_legacy_classes},   // NSConnection, NSURLFileTypeMappings, ...
    {"install_values_kit", gui::values::install_values_kit}, // value-class frameworks (after the fill-only set)
};

// Only C/C++ images with known system dependencies can start with the
// reduced table. Check every mapped dependency too, including runtime packs.
// In particular no class or category may be realized before its providers.
bool simple_image(const MachOImage& image) {
    if (image.flat_namespace()) return false;
    for (const auto& dependency : image.dependencies()) {
        const std::string_view path = dependency.install_name;
        if (path == "/usr/lib/libSystem.B.dylib" || path == "/usr/lib/libc++.1.dylib" ||
            path == "/usr/lib/libc++abi.dylib" || path == "/usr/lib/libunwind.dylib" ||
            path == "@rpath/libclang_rt.alchemy.dylib" ||
            path == "/usr/lib/libcurl.4.dylib" || path == "/usr/lib/libiconv.2.dylib" ||
            path == "/usr/lib/libcharset.1.dylib" || path == "/usr/lib/libz.1.dylib" ||
            path == "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation" ||
            path == "/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices" ||
            path == "/System/Library/Frameworks/SystemConfiguration.framework/Versions/A/SystemConfiguration") continue;
        return false;
    }
    for (const auto& segment : image.segments())
        for (const auto& section : segment.sections)
            if (section.name.starts_with("__objc_") || section.name.starts_with("__swift")) return false;
    for (const auto& imported : image.imports())
        if (imported.symbol.starts_with("_objc_") || imported.symbol.starts_with("__objc_") ||
            imported.symbol.starts_with("_OBJC_") || imported.symbol.starts_with("_CFURLCreate") ||
            imported.symbol.starts_with("_CFSocket") || imported.symbol.starts_with("_SCNetwork") ||
            imported.symbol.starts_with("_SCDynamicStore")) return false;
    return true;
}

enum class InstallSet { all, command_line, remaining };

void install_set(gui::InstallContext install, InstallSet set) {
    // Installers can send Objective-C messages to inspect class clusters.
    // Lazy installation can run inside dlsym on a thread with an existing
    // guest pool. Release only the temporaries made by registration.
    install.objc.with_registration_pool([&] {
        for (const auto& installer : installers) {
            if (set != InstallSet::all && installer.command_line != (set == InstallSet::command_line)) continue;
            registration_audit::Scope scope(installer.name);
            installer.install(install);
            if (perf::enabled()) perf::phase(std::string("providers: ") + installer.name);
        }
    });
}

} // namespace

thread_local DeferredFrameworks* DeferredFrameworks::current_{};

DeferredFrameworks::DeferredFrameworks(ProcessContext& context, const MachOImage& main)
    : previous_(current_), context_(context) {
    // The first pthread normally completes deferred registration. In
    // process fork mode (explicit or automatic) its parent and a fresh child
    // need identical provider addresses before either runs any guest code.
    current_ = !registration_audit::enabled() && ProcessContext::probe_mode() == ProcessContext::ProbeMode::off &&
               !context.auto_process_fork &&
               host::process::environment("ALCHEMY_FORK_MODE") != "process" &&
               host::process::environment("ALCHEMY_EAGER_FRAMEWORKS") != "1" && simple_image(main) ? this : nullptr;
}

DeferredFrameworks::~DeferredFrameworks() { current_ = previous_; }

bool DeferredFrameworks::begin(ProcessContext& context, ObjcRuntime& objc, CoreFoundation& cf) {
    if (!current_ || &current_->context_ != &context) return false;
    current_->objc_ = &objc;
    current_->cf_ = &cf;
    perf::phase("providers: command line");
    return true;
}

void DeferredFrameworks::check_image(ProcessContext& context, const MachOImage& image) {
    if (current_ && &current_->context_ == &context && !simple_image(image))
        complete(context, "providers: image requires frameworks");
}

bool DeferredFrameworks::complete(ProcessContext& context, const char* reason) {
    auto* pending = current_;
    if (!pending || &pending->context_ != &context) return false;
    if (pending->failed_) throw std::runtime_error("framework installation previously failed");
    // Completing a missing binding during the initial load is replayable.
    // A framework first requested by guest code after launch is not.
    if (context.startup_argv) context.dynamic_fork_state = true;
    current_ = nullptr;
    perf::phase(reason);
    try {
        install_set({context, *pending->objc_, *pending->cf_}, InstallSet::remaining);
    } catch (...) {
        pending->failed_ = true;
        current_ = pending;
        throw;
    }
    perf::phase("providers: deferred frameworks ready");
    return true;
}

void install_darwin_gui(ProcessContext& context, ObjcRuntime& objc, CoreFoundation& cf) {
    install_set({context, objc, cf}, DeferredFrameworks::begin(context, objc, cf)
        ? InstallSet::command_line : InstallSet::all);
}

} // namespace alchemy
