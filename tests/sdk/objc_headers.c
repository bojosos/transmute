/* One client for all four Clang language modes. A preprocessing-only pass
   collects the macros introduced by the non-Objective-C prerequisites. */
#define OBJC_SILENCE_GC_DEPRECATIONS 1
#if defined(SDK_BASELINE) && SDK_BASELINE
#include <AvailabilityMacros.h>
#include <TargetConditionals.h>
#include <mach-o/loader.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>
#else
#include <objc/objc.h>

#if OBJC_API_VERSION != 2 || !defined(OBJC_BOOL_DEFINED) || OBJC_BOOL_IS_BOOL != 1
#error Wrong arm64 Objective-C runtime types
#endif
#if !defined(OBJC_OLD_DISPATCH_PROTOTYPES) || OBJC_OLD_DISPATCH_PROTOTYPES
#error arm64 dispatch must use the exact method signature
#endif

/* These declarations must be available before importing runtime.h. */
OBJC_EXPORT BOOL sdk_selector_known(SEL selector, id object);
BOOL sdk_selector_known(SEL selector, id object) {
    return sel_isMapped(selector) && object_getIndexedIvars(object) != NULL;
}

#include <objc/objc-class.h>
typedef char sdk_super_layout[sizeof(struct objc_super) == 16 ? 1 : -1];
typedef char sdk_method_layout[sizeof(struct objc_method_description) == 16 ? 1 : -1];
#include <objc/Object.h>
#include <objc/Protocol.h>
#include <objc/NSObjCRuntime.h>
#include <objc/NSObject.h>
#include <objc/message.h>
#include <objc/objc-api.h>
#include <objc/objc-runtime.h>
#include <objc/runtime.h>
#include <objc/objc-exception.h>
#include <objc/objc-sync.h>
#include <objc/objc-abi.h>
#include <objc/objc-gdb.h>
#include <objc/maptable.h>
#include <objc/List.h>
#include <objc/objc-auto.h>
#include <objc/objc-internal.h>
#include <objc/objc-load.h>
#include <objc/hashtable.h>
#include <objc/hashtable2.h>

typedef char sdk_hash_layout[sizeof(NXHashTablePrototype) == 32 && sizeof(NXHashTable) == 32 &&
                            sizeof(NXHashState) == 8 ? 1 : -1];
typedef char sdk_mach_headers[sizeof(struct mach_header) == 28 && sizeof(struct mach_header_64) == 32 ? 1 : -1];
typedef char sdk_mach_segment[sizeof(struct segment_command_64) == 72 &&
                              offsetof(struct segment_command_64, fileoff) == 40 ? 1 : -1];
typedef char sdk_mach_section[sizeof(struct section_64) == 80 && offsetof(struct section_64, offset) == 48 ? 1 : -1];
typedef char sdk_mach_commands[sizeof(struct dylib_command) == 24 && sizeof(struct entry_point_command) == 24 &&
                               sizeof(struct uuid_command) == 24 && sizeof(struct symtab_command) == 24 ? 1 : -1];

#if !NSINTEGER_DEFINED || !defined(OBJC_SUPER) || !defined(OBJC_DYNAMIC_CLASSES)
#error Missing non-block runtime declarations
#endif
#if !OBJC_GETCLASSHOOK_DEFINED || !OBJC_ADDLOADIMAGEFUNC_DEFINED || !OBJC_SETHOOK_LAZYCLASSNAMER_DEFINED
#error Missing hook API feature checks
#endif
#if _C_ID != '@' || _C_SEL != ':' || _C_BOOL != 'B' || _C_STRUCT_B != '{' || _C_BYREF != 'R'
#error Unexpected Objective-C type encoding
#endif

typedef OBJC_ENUM(NSInteger, SDKMode) { SDKRead = -1, SDKWrite = 1 };
typedef OBJC_OPTIONS(NSUInteger, SDKFlags) { SDKFirst = 1, SDKLast = 2 };
#if defined(__cplusplus) && __cplusplus >= 201103L
static_assert(__is_enum(SDKMode) && SDKMode::SDKRead == -1, "named C++ enum");
static_assert(__is_same(__underlying_type(SDKMode), NSInteger), "signed enum base type");
static_assert(__is_same(SDKFlags, NSUInteger) && (SDKFirst | SDKLast) == 3, "integer flags");
#endif
typedef char sdk_enum_width[sizeof(SDKMode) == 8 && sizeof(SDKFlags) == 8 ? 1 : -1];
typedef char sdk_object_layout[sizeof(struct objc_object) == 8 && sizeof(BOOL) == 1 ? 1 : -1];
typedef char sdk_integer_limits[NSIntegerMin == -9223372036854775807L - 1 &&
                               NSUIntegerMax == 18446744073709551615UL ? 1 : -1];

void sdk_runtime_types(id receiver, SEL selector, objc_hook_lazyClassNamer hook) {
    void *token = objc_autoreleasePoolPush();
    (void)objc_opt_respondsToSelector(receiver, selector);
    (void)_objc_rootHash(receiver);
    (void)objc_collectingEnabled();
#if !__has_feature(objc_arc)
    id slot = nil;
    (void)objc_atomicCompareAndSwapPtrBarrier(nil, receiver, &slot);
    (void)objc_assign_global(nil, &slot);
#endif
    objc_autoreleasePoolPop(token);
    struct objc_super call = {receiver, Nil};
    IMP send = objc_msgSend, forward = _objc_msgForward;
    id (*super2)(struct objc_super *, SEL, ...) = objc_msgSendSuper2;
    Protocol * __unsafe_unretained *protocols = objc_copyProtocolList(NULL);
    Category category = NULL;
    objc_zone_t zone = NULL;
    objc_objectptr_t opaque = OBJC_DYNAMIC_CLASSES;
    objc_setHook_lazyClassNamer(hook, &hook);
    (void)send; (void)forward; (void)protocols; (void)category; (void)zone; (void)opaque;
    (void)super2(&call, selector);
#ifdef __OBJC__
    Protocol *protocol = objc_getProtocol("NSObject");
    NSObject *object = protocol;
    if (![object isProxy]) (void)[object forwardingTargetForSelector:selector];
    (void)[NSObject instanceMethodForSelector:selector];
    (void)[NSObject resolveInstanceMethod:selector];
    (void)object.debugDescription;
#endif
}
#endif
