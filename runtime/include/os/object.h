#ifndef ALCHEMY_OS_OBJECT_H
#define ALCHEMY_OS_OBJECT_H

#ifndef OS_OBJECT_USE_OBJC
#ifdef __OBJC__
#define OS_OBJECT_USE_OBJC 1
#else
#define OS_OBJECT_USE_OBJC 0
#endif
#endif

#if OS_OBJECT_USE_OBJC
#include <objc/NSObject.h>
@interface OS_object : NSObject
@end
typedef OS_object *os_object_t;
#define OS_OBJECT_RETURNS_RETAINED __attribute__((ns_returns_retained))
#define OS_OBJECT_CONSUMED __attribute__((ns_consumed))
#define OS_OBJECT_DECL_CLASS(name) @class OS_##name; typedef OS_##name *name##_t
#else
typedef void *os_object_t;
#define OS_OBJECT_RETURNS_RETAINED
#define OS_OBJECT_CONSUMED
#define OS_OBJECT_DECL_CLASS(name) typedef struct name##_s *name##_t
#endif
#define OS_OBJECT_DECL(name, ...) OS_OBJECT_DECL_CLASS(name)

#ifdef __cplusplus
extern "C" {
#endif
os_object_t os_retain(os_object_t object) OS_OBJECT_RETURNS_RETAINED;
void os_release(OS_OBJECT_CONSUMED os_object_t object);
#ifdef __cplusplus
}
#endif
/* Keep the concrete pointer type, including for opaque C++ handles. */
#define os_retain(object) ((__typeof__(object))os_retain((object)))
#endif
