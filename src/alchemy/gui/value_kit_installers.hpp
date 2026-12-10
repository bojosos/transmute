#pragma once

// Kit-internal entry points shared by the one values::KitProvider instance
// installed by install_values_kit (value_provider.cpp). Kept out of
// value_provider.hpp so standalone framework providers (AVFAudio, CoreHaptics,
// CoreML, CoreData, ...) do not depend on kit-internal method declarations.

#include "alchemy/gui/value_provider.hpp"

namespace alchemy::gui::values {

class KitProvider : public Provider {
public:
    using Provider::Provider;

    void install_network();
    void install_appkit();
    void install_services();
    // install_services' pieces, each in its framework's directory (called in place).
    void install_print_core();            // darwin/printing/print_core_gaps.cpp
    void install_legacy_keychain();       // darwin/security/legacy_keychain.cpp
    void install_sandbox();               // darwin/libsystem/misc/sandbox.cpp
    void install_open_directory();        // darwin/opendirectory/constants.cpp
    void install_iokit_gaps();            // darwin/iokit/iokit_gaps.cpp
    void install_service_management();    // darwin/servicemanagement/job_bless.cpp
    void install_disk_claims();           // darwin/diskarbitration/claims.cpp
    void install_fsevents();              // darwin/coreservices/fsevents.cpp
    void install_apple_events();          // darwin/coreservices/apple_events.cpp
    void install_media();
    void install_foundation();
    void install_selectors();
    void install_menus();
    void install_windows();
    void install_spelling();
};

} // namespace alchemy::gui::values
