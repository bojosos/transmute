#ifndef _OBJC_OBJC_H_
#define _OBJC_OBJC_H_
/* Alchemy's Darwin arm64 object and selector types. */
#include "objc-api.h"
#include <stdbool.h>

/* The same declarations are usable by C, C++, manual retain/release
   and ARC clients. Never erase Clang's ARC ownership annotations. */
#if !__has_feature(objc_arc)
#ifndef __strong
#define __strong
#endif
#ifndef __unsafe_unretained
#define __unsafe_unretained
#endif
#ifndef __autoreleasing
#define __autoreleasing
#endif
#endif

#if !defined(OBJC_TYPES_DEFINED) || !OBJC_TYPES_DEFINED
typedef struct objc_class *Class;
struct objc_object { Class isa OBJC_ISA_AVAILABILITY; };
typedef struct objc_object *id;
#endif
typedef struct objc_selector *SEL;
#ifdef __OBJC__
@class Protocol;
#else
typedef struct objc_object Protocol;
#endif
typedef struct _malloc_zone_t *objc_zone_t;
typedef const void *objc_objectptr_t;
#if OBJC_OLD_DISPATCH_PROTOTYPES
typedef id (*IMP)(id, SEL, ...);
#else
typedef void (*IMP)(void);
#endif
typedef bool BOOL;
#define OBJC_BOOL_DEFINED
#define OBJC_BOOL_IS_BOOL 1
#if __has_feature(objc_bool)
#define YES __objc_yes
#define NO __objc_no
#else
#define YES ((BOOL)1)
#define NO ((BOOL)0)
#endif
#ifndef __DARWIN_NULL
#define __DARWIN_NULL NULL
#endif
#ifndef nil
#if __has_feature(cxx_nullptr)
#define nil nullptr
#else
#define nil __DARWIN_NULL
#endif
#endif
#ifndef Nil
#if __has_feature(cxx_nullptr)
#define Nil nullptr
#else
#define Nil __DARWIN_NULL
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif
const char *sel_getName(SEL selector);
SEL sel_registerName(const char *name);
SEL sel_getUid(const char *name);
BOOL sel_isEqual(SEL a, SEL b);
BOOL sel_isMapped(SEL selector);
const char *object_getClassName(id object);
void *object_getIndexedIvars(id object);
id objc_retainedObject(objc_objectptr_t pointer) OBJC_UNAVAILABLE("use __bridge_transfer");
id objc_unretainedObject(objc_objectptr_t pointer) OBJC_UNAVAILABLE("use __bridge");
objc_objectptr_t objc_unretainedPointer(id object) OBJC_UNAVAILABLE("use __bridge");
#ifdef __cplusplus
}
#endif
#endif
