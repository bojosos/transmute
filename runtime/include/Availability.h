#ifndef ALCHEMY_AVAILABILITY_H
#define ALCHEMY_AVAILABILITY_H
#include "AvailabilityVersions.h"

/* Honor explicit settings in either spelling. The staged SDK links for
 * macOS 11.0 by default. The running guest's OS is queried separately. */
#ifndef __MAC_OS_X_VERSION_MIN_REQUIRED
#if defined(MAC_OS_X_VERSION_MIN_REQUIRED)
#define __MAC_OS_X_VERSION_MIN_REQUIRED MAC_OS_X_VERSION_MIN_REQUIRED
#elif defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__)
#define __MAC_OS_X_VERSION_MIN_REQUIRED __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__
#elif defined(__ENVIRONMENT_OS_VERSION_MIN_REQUIRED__)
#define __MAC_OS_X_VERSION_MIN_REQUIRED __ENVIRONMENT_OS_VERSION_MIN_REQUIRED__
#else
#define __MAC_OS_X_VERSION_MIN_REQUIRED __MAC_11_0
#endif
#endif
#ifndef __MAC_OS_X_VERSION_MAX_ALLOWED
#if defined(MAC_OS_X_VERSION_MAX_ALLOWED)
#define __MAC_OS_X_VERSION_MAX_ALLOWED MAC_OS_X_VERSION_MAX_ALLOWED
#elif __MAC_OS_X_VERSION_MIN_REQUIRED > __MAC_11_0
#define __MAC_OS_X_VERSION_MAX_ALLOWED __MAC_OS_X_VERSION_MIN_REQUIRED
#else
#define __MAC_OS_X_VERSION_MAX_ALLOWED __MAC_11_0
#endif
#endif
#if __MAC_OS_X_VERSION_MAX_ALLOWED < __MAC_OS_X_VERSION_MIN_REQUIRED
#error The maximum allowed macOS version is below the deployment target
#endif

#ifndef __API_TO_BE_DEPRECATED
#define __API_TO_BE_DEPRECATED 100000
#endif
#ifndef __API_TO_BE_DEPRECATED_MACOS
#define __API_TO_BE_DEPRECATED_MACOS 100000
#endif

#if defined(__clang__)
/* Convert a platform clause into arguments to one availability attribute.
 * Clang selects the clause for its target and handles weak references. */
#define __ALC_PLATFORM_macos(...) macos, __VA_ARGS__
#define __ALC_PLATFORM_macosx(...) macos, __VA_ARGS__
#define __ALC_PLATFORM_ios(...) ios, __VA_ARGS__
#define __ALC_PLATFORM_tvos(...) tvos, __VA_ARGS__
#define __ALC_PLATFORM_watchos(...) watchos, __VA_ARGS__
#define __ALC_PLATFORM_macCatalyst(...) maccatalyst, __VA_ARGS__
#define __ALC_PLATFORM_maccatalyst(...) maccatalyst, __VA_ARGS__
#define __ALC_PLATFORM_visionos(...) visionos, __VA_ARGS__
#define __ALC_PLATFORM_xros(...) xros, __VA_ARGS__
#define __ALC_PLATFORM_driverkit(...) driverkit, __VA_ARGS__
#define __ALC_PLATFORM_bridgeos(...) bridgeos, __VA_ARGS__
#define __ALC_PLATFORM_macOSApplicationExtension(...) macos_app_extension, __VA_ARGS__
#define __ALC_PLATFORM_iOSApplicationExtension(...) ios_app_extension, __VA_ARGS__
#define __ALC_PLATFORM_tvOSApplicationExtension(...) tvos_app_extension, __VA_ARGS__
#define __ALC_PLATFORM_watchOSApplicationExtension(...) watchos_app_extension, __VA_ARGS__
#define __ALC_PLATFORM_macCatalystApplicationExtension(...) maccatalyst_app_extension, __VA_ARGS__
#define __ALC_PLATFORM_visionOSApplicationExtension(...) visionos_app_extension, __VA_ARGS__

#define __ALC_AVAILABILITY(...) __attribute__((availability(__VA_ARGS__)))
#define __ALC_INTRO(platform, start) __ALC_AVAILABILITY(platform, introduced=start)
#define __ALC_DEPRECATE(reason, platform, start, end) \
    __ALC_AVAILABILITY(platform, introduced=start, deprecated=end, reason)
#define __ALC_OBSOLETE(reason, platform, start, end, stop) \
    __ALC_AVAILABILITY(platform, introduced=start, deprecated=end, obsoleted=stop, reason)
#define __ALC_EXPAND_CLAUSE(op, ...) op(__VA_ARGS__)
#define __ALC_AVAIL(_, spec) __ALC_EXPAND_CLAUSE(__ALC_INTRO, __ALC_PLATFORM_##spec)
#define __ALC_DEPR(reason, spec) __ALC_EXPAND_CLAUSE(__ALC_DEPRECATE, reason, __ALC_PLATFORM_##spec)
#define __ALC_OBS(reason, spec) __ALC_EXPAND_CLAUSE(__ALC_OBSOLETE, reason, __ALC_PLATFORM_##spec)
#define __ALC_UNAVAIL(_, name) __ALC_AVAILABILITY(name, unavailable)

/* Expand each platform separately so that commas in version ranges remain
 * inside their clauses until the attribute is emitted. */
#define __ALC_MAP1(f, c, p) f(c, p)
#define __ALC_MAP2(f, c, p, ...) f(c, p) __ALC_MAP1(f, c, __VA_ARGS__)
#define __ALC_MAP3(f, c, p, ...) f(c, p) __ALC_MAP2(f, c, __VA_ARGS__)
#define __ALC_MAP4(f, c, p, ...) f(c, p) __ALC_MAP3(f, c, __VA_ARGS__)
#define __ALC_MAP5(f, c, p, ...) f(c, p) __ALC_MAP4(f, c, __VA_ARGS__)
#define __ALC_MAP6(f, c, p, ...) f(c, p) __ALC_MAP5(f, c, __VA_ARGS__)
#define __ALC_MAP7(f, c, p, ...) f(c, p) __ALC_MAP6(f, c, __VA_ARGS__)
#define __ALC_MAP8(f, c, p, ...) f(c, p) __ALC_MAP7(f, c, __VA_ARGS__)
#define __ALC_MAP9(f, c, p, ...) f(c, p) __ALC_MAP8(f, c, __VA_ARGS__)
#define __ALC_MAP10(f, c, p, ...) f(c, p) __ALC_MAP9(f, c, __VA_ARGS__)
#define __ALC_MAP11(f, c, p, ...) f(c, p) __ALC_MAP10(f, c, __VA_ARGS__)
#define __ALC_MAP12(f, c, p, ...) f(c, p) __ALC_MAP11(f, c, __VA_ARGS__)
#define __ALC_MAP13(f, c, p, ...) f(c, p) __ALC_MAP12(f, c, __VA_ARGS__)
#define __ALC_CHOOSE_MAP(a,b,c,d,e,f,g,h,i,j,k,l,m,op,...) op
#define __ALC_PLATFORMS(f, c, ...) \
    __ALC_CHOOSE_MAP(__VA_ARGS__, __ALC_MAP13, __ALC_MAP12, __ALC_MAP11, __ALC_MAP10, \
                     __ALC_MAP9, __ALC_MAP8, __ALC_MAP7, __ALC_MAP6, __ALC_MAP5, __ALC_MAP4, \
                     __ALC_MAP3, __ALC_MAP2, __ALC_MAP1, 0)(f, c, __VA_ARGS__)
#define __API_AVAILABLE(...) __ALC_PLATFORMS(__ALC_AVAIL, 0, __VA_ARGS__)
#define __API_UNAVAILABLE(...) __ALC_PLATFORMS(__ALC_UNAVAIL, 0, __VA_ARGS__)
#define __API_DEPRECATED(msg, ...) __ALC_PLATFORMS(__ALC_DEPR, message=msg, __VA_ARGS__)
#define __API_DEPRECATED_WITH_REPLACEMENT(fn, ...) __ALC_PLATFORMS(__ALC_DEPR, replacement=fn, __VA_ARGS__)
#define __API_OBSOLETED(msg, ...) __ALC_PLATFORMS(__ALC_OBS, message=msg, __VA_ARGS__)
#define __API_OBSOLETED_WITH_REPLACEMENT(fn, ...) __ALC_PLATFORMS(__ALC_OBS, replacement=fn, __VA_ARGS__)

#else
#define __ALC_AVAILABILITY(...)
#define __API_AVAILABLE(...)
#define __API_UNAVAILABLE(...)
#define __API_DEPRECATED(...)
#define __API_DEPRECATED_WITH_REPLACEMENT(...)
#define __API_OBSOLETED(...)
#define __API_OBSOLETED_WITH_REPLACEMENT(...)
#endif

#define __OSX_AVAILABLE(v) __ALC_AVAILABILITY(macos, introduced=v)
#define __OSX_UNAVAILABLE __ALC_AVAILABILITY(macos, unavailable)
#define __OSX_DEPRECATED(a, b, msg) __ALC_AVAILABILITY(macos, introduced=a, deprecated=b, message=msg)

/* The older two-platform interface accepts integer version names. Clang
 * requires dotted tokens in its availability attribute. */
#define __ALC_OSX_1000(f) f(10.0)
#define __ALC_OSX_1010(f) f(10.1)
#define __ALC_OSX_1020(f) f(10.2)
#define __ALC_OSX_1030(f) f(10.3)
#define __ALC_OSX_1040(f) f(10.4)
#define __ALC_OSX_1050(f) f(10.5)
#define __ALC_OSX_1060(f) f(10.6)
#define __ALC_OSX_1070(f) f(10.7)
#define __ALC_OSX_1080(f) f(10.8)
#define __ALC_OSX_1090(f) f(10.9)
#define __ALC_OSX_101000(f) f(10.10)
#define __ALC_OSX_101002(f) f(10.10.2)
#define __ALC_OSX_101003(f) f(10.10.3)
#define __ALC_OSX_101100(f) f(10.11)
#define __ALC_OSX_101102(f) f(10.11.2)
#define __ALC_OSX_101103(f) f(10.11.3)
#define __ALC_OSX_101104(f) f(10.11.4)
#define __ALC_OSX_101200(f) f(10.12)
#define __ALC_OSX_101201(f) f(10.12.1)
#define __ALC_OSX_101202(f) f(10.12.2)
#define __ALC_OSX_101204(f) f(10.12.4)
#define __ALC_OSX_101300(f) f(10.13)
#define __ALC_OSX_101301(f) f(10.13.1)
#define __ALC_OSX_101302(f) f(10.13.2)
#define __ALC_OSX_101304(f) f(10.13.4)
#define __ALC_OSX_101400(f) f(10.14)
#define __ALC_OSX_101401(f) f(10.14.1)
#define __ALC_OSX_101404(f) f(10.14.4)
#define __ALC_OSX_101405(f) f(10.14.5)
#define __ALC_OSX_101406(f) f(10.14.6)
#define __ALC_OSX_101500(f) f(10.15)
#define __ALC_OSX_101501(f) f(10.15.1)
#define __ALC_OSX_101504(f) f(10.15.4)
#define __ALC_OSX_101600(f) f(10.16)
#define __ALC_OSX_110000(f) f(11.0)
#define __ALC_OSX_110100(f) f(11.1)
#define __ALC_OSX_110300(f) f(11.3)
#define __ALC_OSX_110400(f) f(11.4)
#define __ALC_OSX_110500(f) f(11.5)
#define __ALC_OSX_110600(f) f(11.6)
#define __ALC_OSX_120000(f) f(12.0)
#define __ALC_OSX_120100(f) f(12.1)
#define __ALC_OSX_120200(f) f(12.2)
#define __ALC_OSX_120300(f) f(12.3)
#define __ALC_OSX_120400(f) f(12.4)
#define __ALC_OSX_120500(f) f(12.5)
#define __ALC_OSX_120600(f) f(12.6)
#define __ALC_OSX_120700(f) f(12.7)
#define __ALC_OSX_130000(f) f(13.0)
#define __ALC_OSX_130100(f) f(13.1)
#define __ALC_OSX_130200(f) f(13.2)
#define __ALC_OSX_130300(f) f(13.3)
#define __ALC_OSX_130400(f) f(13.4)
#define __ALC_OSX_130500(f) f(13.5)
#define __ALC_OSX_130600(f) f(13.6)
#define __ALC_OSX_130700(f) f(13.7)
#define __ALC_OSX_140000(f) f(14.0)
#define __ALC_OSX___MAC_NA(f) f##_NA
#define __ALC_OSX_FIELD(value, f) __ALC_OSX_##value(f)
#define __ALC_OSX_START(v) introduced=v
#define __ALC_OSX_START_NA unavailable
#define __ALC_OSX_END(v) , deprecated=v
#define __ALC_OSX_END_NA
#define __OSX_AVAILABLE_STARTING(mac, phone) \
    __ALC_AVAILABILITY(macos, __ALC_OSX_FIELD(mac, __ALC_OSX_START))
#define __OSX_AVAILABLE_BUT_DEPRECATED(mac, dep, phone, phoneDep) \
    __ALC_AVAILABILITY(macos, __ALC_OSX_FIELD(mac, __ALC_OSX_START) __ALC_OSX_FIELD(dep, __ALC_OSX_END))
#define __OSX_AVAILABLE_BUT_DEPRECATED_MSG(mac, dep, phone, phoneDep, msg) \
    __ALC_AVAILABILITY(macos, __ALC_OSX_FIELD(mac, __ALC_OSX_START) __ALC_OSX_FIELD(dep, __ALC_OSX_END), message=msg)
#endif
