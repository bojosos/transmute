#ifndef _OBJC_OBJC_API_H_
#define _OBJC_OBJC_API_H_
/* Clang declarations for Alchemy's LP64 macOS guest SDK. */
#include <AvailabilityMacros.h>
#include <TargetConditionals.h>
#include <stddef.h>

#ifndef OBJC_API_VERSION
#define OBJC_API_VERSION 2
#endif
#define OBJC_NO_GC 1
#ifndef NS_ENFORCE_NSOBJECT_DESIGNATED_INITIALIZER
#define NS_ENFORCE_NSOBJECT_DESIGNATED_INITIALIZER 1
#endif

/* The arm64 calling convention requires the caller to supply the real
   method signature, even when a client requests the old variadic ABI. */
#if defined(__arm64__) && !defined(__swift__)
#undef OBJC_OLD_DISPATCH_PROTOTYPES
#endif
#ifndef OBJC_OLD_DISPATCH_PROTOTYPES
#define OBJC_OLD_DISPATCH_PROTOTYPES 0
#endif

#ifdef __cplusplus
#define OBJC_EXTERN extern "C"
#else
#define OBJC_EXTERN extern
#endif
#define OBJC_VISIBLE __attribute__((visibility("default")))
#define OBJC_EXPORT OBJC_EXTERN OBJC_VISIBLE
#define OBJC_IMPORT extern
#define OBJC_INLINE __inline
#define OBJC_ROOT_CLASS __attribute__((objc_root_class))
#define OBJC_NOESCAPE __attribute__((noescape))
#define OBJC_NOT_TAIL_CALLED __attribute__((not_tail_called))
#define OBJC_UNAVAILABLE(reason) __attribute__((unavailable(reason)))
#define OBJC_DEPRECATED(reason) __attribute__((deprecated(reason)))
#define OBJC_ISA_AVAILABILITY __attribute__((deprecated))
#define OBJC_AVAILABLE(mac, ios, tv, watch, bridge) __OSX_AVAILABLE(mac)
#define OBJC_OSX_AVAILABLE_OTHERS_UNAVAILABLE(mac) __OSX_AVAILABLE(mac)
#define OBJC_OSX_DEPRECATED_OTHERS_UNAVAILABLE(first, last, reason) __OSX_DEPRECATED(first, last, reason)
#if __has_feature(objc_arc)
#define OBJC_ARC_UNAVAILABLE OBJC_UNAVAILABLE("requires manual reference counting")
#else
#define OBJC_ARC_UNAVAILABLE
#endif
#ifdef __arm64__
#define OBJC_ARM64_UNAVAILABLE OBJC_UNAVAILABLE("unavailable on arm64")
#else
#define OBJC_ARM64_UNAVAILABLE
#endif
#ifdef __OBJC__
#define OBJC_RETURNS_RETAINED __attribute__((ns_returns_retained))
#define OBJC_COLD __attribute__((cold))
#define OBJC_NORETURN __attribute__((noreturn))
#else
#define OBJC_RETURNS_RETAINED
#define OBJC_COLD
#define OBJC_NORETURN
#endif

/* Used in a typedef. Options stay integers in C++ so flags can be combined. */
#if defined(__cplusplus) && __cplusplus >= 201103L
#ifdef __OBJC__
#define OBJC_ENUM(type, name) enum name : type name; enum name : type
#else
/* Plain C++ requires a standalone enum declaration. The caller's typedef
   names its underlying type, then the enum introduces its own type name. */
#define __ALCHEMY_OBJC_ENUM_CPP(type, name) type __objc_enum_base_##name; enum name : __objc_enum_base_##name
#define OBJC_ENUM(type, name) __ALCHEMY_OBJC_ENUM_CPP(type, name)
#endif
#define OBJC_OPTIONS(type, name) type name; enum : type
#elif !defined(__cplusplus) && __has_feature(objc_fixed_enum)
#define OBJC_ENUM(type, name) enum name : type name; enum name : type
#define OBJC_OPTIONS(type, name) OBJC_ENUM(type, name)
#else
#define OBJC_ENUM(type, name) type name; enum
#define OBJC_OPTIONS(type, name) type name; enum
#endif
#endif
