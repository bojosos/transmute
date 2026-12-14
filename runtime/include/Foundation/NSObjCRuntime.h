#ifndef ALCHEMY_NSOBJCRUNTIME_H
#define ALCHEMY_NSOBJCRUNTIME_H
#include "../os/availability.h"
#include "../objc/objc.h"
#include <stddef.h>
#include <stdint.h>

typedef long NSInteger;
typedef unsigned long NSUInteger;
typedef unsigned short unichar;
typedef double NSTimeInterval;
typedef NSInteger NSQualityOfService;
enum {
    NSQualityOfServiceUserInteractive = 0x21,
    NSQualityOfServiceUserInitiated = 0x19,
    NSQualityOfServiceUtility = 0x11,
    NSQualityOfServiceBackground = 0x09,
    NSQualityOfServiceDefault = -1
};
typedef struct _NSZone NSZone;
typedef struct _NSOperatingSystemVersion {
    NSInteger majorVersion, minorVersion, patchVersion;
} NSOperatingSystemVersion;
#define NSIntegerMax __LONG_MAX__
#define NSIntegerMin (-NSIntegerMax - 1L)
#define NSUIntegerMax (2UL * NSIntegerMax + 1UL)
#define NSNotFound NSIntegerMax

/* Preserve the argument types and evaluate expressions with side effects once. */
#ifndef MIN
#define MIN(a, b) __extension__ ({ __typeof__(a) __ns_min_x = (a); __typeof__(b) __ns_min_y = (b); \
    __ns_min_x < __ns_min_y ? __ns_min_x : __ns_min_y; })
#endif
#ifndef MAX
#define MAX(a, b) __extension__ ({ __typeof__(a) __ns_max_x = (a); __typeof__(b) __ns_max_y = (b); \
    __ns_max_x > __ns_max_y ? __ns_max_x : __ns_max_y; })
#endif

#ifdef __cplusplus
#define FOUNDATION_EXPORT extern "C"
#define NS_OPTIONS(type, name) type name; enum : type
#else
#define FOUNDATION_EXPORT extern
#define NS_OPTIONS(type, name) NS_ENUM(type, name)
#endif
#ifdef __OBJC__
#define NS_ENUM(type, name) enum name : type name; enum name : type
#else
#define NS_ENUM(type, name) type name; enum : type
#endif
#define NS_ASSUME_NONNULL_BEGIN _Pragma("clang assume_nonnull begin")
#define NS_ASSUME_NONNULL_END _Pragma("clang assume_nonnull end")
#define NS_FORMAT_FUNCTION(index, args) __attribute__((format(__NSString__, index, args)))
#define NS_REQUIRES_NIL_TERMINATION __attribute__((sentinel))
#define NS_DESIGNATED_INITIALIZER __attribute__((objc_designated_initializer))
#define NS_UNAVAILABLE __attribute__((unavailable))
typedef NS_ENUM(NSInteger, NSComparisonResult) {
    NSOrderedAscending = -1, NSOrderedSame = 0, NSOrderedDescending = 1
};
#endif
