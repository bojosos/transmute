#ifndef ALCHEMY_OBJC_TYPES_H
#define ALCHEMY_OBJC_TYPES_H
/* Alchemy's Darwin arm64 object and selector types. */
typedef struct objc_class *Class;
typedef struct objc_selector *SEL;
#ifdef __OBJC__
@class Protocol;
#else
typedef struct objc_object { Class isa; } *id;
typedef struct objc_object Protocol;
#endif
typedef void (*IMP)(void);
#ifdef __cplusplus
typedef bool BOOL;
#else
typedef _Bool BOOL;
#endif
#define OBJC_BOOL_IS_BOOL 1
#ifdef __OBJC__
#define YES __objc_yes
#define NO __objc_no
#else
#define YES ((BOOL)1)
#define NO ((BOOL)0)
#endif
#if defined(__cplusplus) && __cplusplus >= 201103L
#define nil nullptr
#define Nil nullptr
#else
#define nil ((id)0)
#define Nil ((Class)0)
#endif

#ifdef __cplusplus
extern "C" {
#endif
const char *sel_getName(SEL selector);
SEL sel_registerName(const char *name);
SEL sel_getUid(const char *name);
BOOL sel_isEqual(SEL a, SEL b);
const char *object_getClassName(id object);
#ifdef __cplusplus
}
#endif
#endif
