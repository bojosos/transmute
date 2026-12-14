/* Clang -verify checks both the presence and the location of diagnostics. */
#include <AvailabilityMacros.h>
#include <AvailabilityVersions.h>
#include <os/availability.h>

#if __MAC_OS_X_VERSION_MIN_REQUIRED != EXPECTED_MIN || \
    MAC_OS_X_VERSION_MIN_REQUIRED != __MAC_OS_X_VERSION_MIN_REQUIRED
#error Deployment target must follow the compiler
#endif
#if MAC_OS_X_VERSION_MAX_ALLOWED != __MAC_OS_X_VERSION_MAX_ALLOWED || \
    MAC_OS_X_VERSION_MAX_ALLOWED != EXPECTED_SDK
#error Incorrect SDK availability ceiling
#endif
#if __MAC_10_9 != 1090 || MAC_OS_X_VERSION_10_10 != 101000 || MAC_OS_VERSION_14_0 != 140000
#error Incorrect desktop version encoding
#endif

extern void modern(void) API_AVAILABLE(ios(14.0), macos(14.0), watchos(7.0), tvos(14.0));
extern void mobile(void) API_UNAVAILABLE(ios, macos);
extern void desktop(void) API_UNAVAILABLE(ios, watchos);
extern void old(void) API_DEPRECATED("Use desktop", macos(10.6, 11.0), ios(9.0, 10.0));
extern void replaced(void) API_DEPRECATED_WITH_REPLACEMENT("desktop", macos(10.5, 11.0));
extern void legacy(void) __OSX_AVAILABLE_STARTING(__MAC_10_6, __IPHONE_NA);
extern void still_here(void) __OSX_AVAILABLE_BUT_DEPRECATED(__MAC_10_15_4, __MAC_NA, __IPHONE_NA, __IPHONE_NA);
extern void retired(void) __OSX_AVAILABLE_BUT_DEPRECATED_MSG(__MAC_10_6, __MAC_11_0, __IPHONE_NA, __IPHONE_NA, "retired");
extern void mobile_only(void) __OSX_AVAILABLE_STARTING(__MAC_NA, __IPHONE_5_0);

void check_annotations(void) {
    legacy();
    still_here();
    desktop();
    if (__builtin_available(macOS 14.0, *)) modern();
    modern();      // expected-warning {{is only available on macOS 14}}
    old();         // expected-warning {{is deprecated}}
    replaced();    // expected-warning {{is deprecated}}
    retired();     // expected-warning {{is deprecated}}
}

void check_unavailable(void) {
    mobile();      // expected-error {{is unavailable}}
    mobile_only(); // expected-error {{is unavailable}}
}
