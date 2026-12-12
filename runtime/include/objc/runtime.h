#ifndef ALCHEMY_OBJC_RUNTIME_H
#define ALCHEMY_OBJC_RUNTIME_H
#include "objc.h"
#include <stddef.h>

typedef struct objc_method *Method;
typedef struct objc_ivar *Ivar;
typedef struct objc_property *objc_property_t;
typedef unsigned long objc_AssociationPolicy;
enum {
    OBJC_ASSOCIATION_ASSIGN = 0, OBJC_ASSOCIATION_RETAIN_NONATOMIC = 1, OBJC_ASSOCIATION_COPY_NONATOMIC = 3,
    OBJC_ASSOCIATION_RETAIN = 01401, OBJC_ASSOCIATION_COPY = 01403
};

#ifdef __cplusplus
extern "C" {
#endif
Class object_getClass(id object);
Class object_setClass(id object, Class cls);
BOOL object_isClass(id object);
id object_getIvar(id object, Ivar ivar);
void object_setIvar(id object, Ivar ivar, id value);
Class objc_getClass(const char *name);
Class objc_getMetaClass(const char *name);
Class objc_lookUpClass(const char *name);
int objc_getClassList(Class *buffer, int count);
Class *objc_copyClassList(unsigned int *count);
Class objc_allocateClassPair(Class parent, const char *name, size_t extraBytes);
void objc_registerClassPair(Class cls);
void objc_disposeClassPair(Class cls);
const char *class_getName(Class cls);
Class class_getSuperclass(Class cls);
BOOL class_isMetaClass(Class cls);
size_t class_getInstanceSize(Class cls);
BOOL class_respondsToSelector(Class cls, SEL selector);
BOOL class_conformsToProtocol(Class cls, Protocol *protocol);
BOOL class_addProtocol(Class cls, Protocol *protocol);
Method class_getInstanceMethod(Class cls, SEL selector);
Method class_getClassMethod(Class cls, SEL selector);
Method *class_copyMethodList(Class cls, unsigned int *count);
IMP class_getMethodImplementation(Class cls, SEL selector);
BOOL class_addMethod(Class cls, SEL selector, IMP implementation, const char *types);
IMP class_replaceMethod(Class cls, SEL selector, IMP implementation, const char *types);
SEL method_getName(Method method);
const char *method_getTypeEncoding(Method method);
unsigned int method_getNumberOfArguments(Method method);
IMP method_getImplementation(Method method);
IMP method_setImplementation(Method method, IMP implementation);
void method_exchangeImplementations(Method first, Method second);
Ivar class_getInstanceVariable(Class cls, const char *name);
Ivar *class_copyIvarList(Class cls, unsigned int *count);
const char *ivar_getName(Ivar ivar);
const char *ivar_getTypeEncoding(Ivar ivar);
ptrdiff_t ivar_getOffset(Ivar ivar);
objc_property_t class_getProperty(Class cls, const char *name);
objc_property_t *class_copyPropertyList(Class cls, unsigned int *count);
const char *property_getName(objc_property_t property);
const char *property_getAttributes(objc_property_t property);
Protocol *objc_getProtocol(const char *name);
const char *protocol_getName(Protocol *protocol);
BOOL protocol_conformsToProtocol(Protocol *protocol, Protocol *other);
void objc_setAssociatedObject(id object, const void *key, id value, objc_AssociationPolicy policy);
id objc_getAssociatedObject(id object, const void *key);
void objc_removeAssociatedObjects(id object);
#ifdef __cplusplus
}
#endif
#endif
