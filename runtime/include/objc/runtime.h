#ifndef _OBJC_RUNTIME_H
#define _OBJC_RUNTIME_H
#include "objc.h"
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

#if !defined(OBJC_TYPES_DEFINED) || !OBJC_TYPES_DEFINED
typedef struct objc_method *Method;
typedef struct objc_ivar *Ivar;
typedef struct objc_category *Category;
typedef struct objc_property *objc_property_t;
#endif
#define OBJC_GETCLASSHOOK_DEFINED 1
#define OBJC_ADDLOADIMAGEFUNC_DEFINED 1
#define OBJC_ADDLOADIMAGEFUNC2_DEFINED 1
#define OBJC_SETHOOK_LAZYCLASSNAMER_DEFINED 1
#define OBJC_ISUNIQUELYREFERENCED_DEFINED 1
typedef BOOL (*objc_hook_getClass)(const char *name, Class *outClass);
typedef BOOL (*objc_hook_getImageName)(Class cls, const char **outImageName);
typedef const char *(*objc_hook_lazyClassNamer)(Class cls);
struct mach_header;
struct _dyld_section_location_info_s;
typedef void (*objc_func_loadImage)(const struct mach_header *header);
typedef void (*objc_func_loadImage2)(const struct mach_header *header, struct _dyld_section_location_info_s *sections);
typedef struct {
    const char *name;
    const char *value;
} objc_property_attribute_t;
struct objc_method_description {
    SEL name;
    char *types;
};
typedef unsigned long objc_AssociationPolicy;
enum {
    OBJC_ASSOCIATION_ASSIGN = 0, OBJC_ASSOCIATION_RETAIN_NONATOMIC = 1, OBJC_ASSOCIATION_COPY_NONATOMIC = 3,
    OBJC_ASSOCIATION_RETAIN = 01401, OBJC_ASSOCIATION_COPY = 01403
};

/* Characters in Objective-C method, ivar and property type encodings. */
#define _C_ID '@'
#define _C_SEL ':'
#define _C_CLASS '#'
#define _C_PTR '^'
#define _C_CHARPTR '*'
#define _C_VOID 'v'
#define _C_UNDEF '?'
#define _C_ATOM '%'
#define _C_BOOL 'B'
#define _C_CHR 'c'
#define _C_UCHR 'C'
#define _C_SHT 's'
#define _C_USHT 'S'
#define _C_INT 'i'
#define _C_UINT 'I'
#define _C_LNG 'l'
#define _C_ULNG 'L'
#define _C_LNG_LNG 'q'
#define _C_ULNG_LNG 'Q'
#define _C_INT128 't'
#define _C_UINT128 'T'
#define _C_FLT 'f'
#define _C_DBL 'd'
#define _C_LNG_DBL 'D'
#define _C_COMPLEX 'j'
#define _C_BFLD 'b'
#define _C_VECTOR '!'
#define _C_ARY_B '['
#define _C_ARY_E ']'
#define _C_STRUCT_B '{'
#define _C_STRUCT_E '}'
#define _C_UNION_B '('
#define _C_UNION_E ')'
#define _C_CONST 'r'
#define _C_ATOMIC 'A'
#define _C_IN 'n'
#define _C_OUT 'o'
#define _C_INOUT 'N'
#define _C_BYCOPY 'O'
#define _C_BYREF 'R'
#define _C_ONEWAY 'V'
#define _C_GNUREGISTER '+'

#ifdef __cplusplus
extern "C" {
#endif
Class object_getClass(id object);
Class object_setClass(id object, Class cls);
BOOL object_isClass(id object);
BOOL objc_isUniquelyReferenced(id object);
id object_copy(id object, size_t extraBytes) OBJC_ARC_UNAVAILABLE;
id object_copyFromZone(id object, size_t extraBytes, void *zone);
id object_dispose(id object) OBJC_ARC_UNAVAILABLE;
Ivar object_getInstanceVariable(id object, const char *name, void **outValue) OBJC_ARC_UNAVAILABLE;
Ivar object_setInstanceVariable(id object, const char *name, void *value) OBJC_ARC_UNAVAILABLE;
Ivar object_setInstanceVariableWithStrongDefault(id object, const char *name, void *value) OBJC_ARC_UNAVAILABLE;
id object_getIvar(id object, Ivar ivar);
void object_setIvar(id object, Ivar ivar, id value);
void object_setIvarWithStrongDefault(id object, Ivar ivar, id value);
Class objc_getClass(const char *name);
Class objc_getFutureClass(const char *name) OBJC_ARC_UNAVAILABLE;
Class objc_getRequiredClass(const char *name);
Class objc_getMetaClass(const char *name);
Class objc_lookUpClass(const char *name);
int objc_getClassList(Class *buffer, int count);
Class *objc_copyClassList(unsigned int *count);
#define OBJC_DYNAMIC_CLASSES ((const void *)-1)
#ifdef __BLOCKS__
void objc_enumerateClasses(const void *image, const char *namePrefix, Protocol *conformingTo,
                           Class subclassing, void (^block)(Class cls, BOOL *stop));
#endif
const char **objc_copyImageNames(unsigned int *count);
const char **objc_copyClassNamesForImage(const char *image, unsigned int *count);
Class *objc_copyClassesForImage(const char *image, unsigned int *count);
void objc_addLoadImageFunc(objc_func_loadImage callback);
void objc_addLoadImageFunc2(objc_func_loadImage2 callback);
void objc_setHook_getClass(objc_hook_getClass hook, objc_hook_getClass *previous);
void objc_setHook_getImageName(objc_hook_getImageName hook, objc_hook_getImageName *previous);
void objc_setHook_lazyClassNamer(objc_hook_lazyClassNamer hook, objc_hook_lazyClassNamer *previous);
Class objc_allocateClassPair(Class parent, const char *name, size_t extraBytes);
void objc_registerClassPair(Class cls);
void objc_disposeClassPair(Class cls);
Class objc_duplicateClass(Class original, const char *name, size_t extraBytes);
const char *class_getName(Class cls);
const char *class_getImageName(Class cls);
int class_getVersion(Class cls);
void class_setVersion(Class cls, int version);
Class class_getSuperclass(Class cls);
Class class_setSuperclass(Class cls, Class parent) OBJC_DEPRECATED("changing a superclass is discouraged");
BOOL class_isMetaClass(Class cls);
size_t class_getInstanceSize(Class cls);
id class_createInstance(Class cls, size_t extraBytes) OBJC_RETURNS_RETAINED;
id class_createInstanceFromZone(Class cls, size_t extraBytes, void *zone);
id objc_constructInstance(Class cls, void *memory) OBJC_ARC_UNAVAILABLE;
void *objc_destructInstance(id object) OBJC_ARC_UNAVAILABLE;
BOOL class_respondsToSelector(Class cls, SEL selector);
BOOL class_conformsToProtocol(Class cls, Protocol *protocol);
BOOL class_addProtocol(Class cls, Protocol *protocol);
Protocol * __unsafe_unretained *class_copyProtocolList(Class cls, unsigned int *count);
Method class_getInstanceMethod(Class cls, SEL selector);
Method class_getClassMethod(Class cls, SEL selector);
Method *class_copyMethodList(Class cls, unsigned int *count);
IMP class_getMethodImplementation(Class cls, SEL selector);
BOOL class_addMethod(Class cls, SEL selector, IMP implementation, const char *types);
IMP class_replaceMethod(Class cls, SEL selector, IMP implementation, const char *types);
SEL method_getName(Method method);
const char *method_getTypeEncoding(Method method);
unsigned int method_getNumberOfArguments(Method method);
struct objc_method_description *method_getDescription(Method method);
char *method_copyReturnType(Method method);
char *method_copyArgumentType(Method method, unsigned int index);
void method_getReturnType(Method method, char *buffer, size_t length);
void method_getArgumentType(Method method, unsigned int index, char *buffer, size_t length);
IMP method_getImplementation(Method method);
IMP method_setImplementation(Method method, IMP implementation);
void method_exchangeImplementations(Method first, Method second);
BOOL class_addIvar(Class cls, const char *name, size_t size, unsigned char alignment, const char *types);
Ivar class_getInstanceVariable(Class cls, const char *name);
Ivar class_getClassVariable(Class cls, const char *name);
const unsigned char *class_getIvarLayout(Class cls);
void class_setIvarLayout(Class cls, const unsigned char *layout);
const unsigned char *class_getWeakIvarLayout(Class cls);
void class_setWeakIvarLayout(Class cls, const unsigned char *layout);
Ivar *class_copyIvarList(Class cls, unsigned int *count);
const char *ivar_getName(Ivar ivar);
const char *ivar_getTypeEncoding(Ivar ivar);
ptrdiff_t ivar_getOffset(Ivar ivar);
objc_property_t class_getProperty(Class cls, const char *name);
objc_property_t *class_copyPropertyList(Class cls, unsigned int *count);
BOOL class_addProperty(Class cls, const char *name, const objc_property_attribute_t *attributes, unsigned int count);
void class_replaceProperty(Class cls, const char *name, const objc_property_attribute_t *attributes, unsigned int count);
const char *property_getName(objc_property_t property);
const char *property_getAttributes(objc_property_t property);
objc_property_attribute_t *property_copyAttributeList(objc_property_t property, unsigned int *count);
char *property_copyAttributeValue(objc_property_t property, const char *name);
Protocol *objc_getProtocol(const char *name);
Protocol * __unsafe_unretained *objc_copyProtocolList(unsigned int *count);
Protocol *objc_allocateProtocol(const char *name);
void objc_registerProtocol(Protocol *protocol);
void protocol_addProtocol(Protocol *protocol, Protocol *addition);
void protocol_addMethodDescription(Protocol *protocol, SEL selector, const char *types, BOOL required, BOOL instance);
void protocol_addProperty(Protocol *protocol, const char *name, const objc_property_attribute_t *attributes,
                          unsigned int count, BOOL required, BOOL instance);
const char *protocol_getName(Protocol *protocol);
BOOL protocol_conformsToProtocol(Protocol *protocol, Protocol *other);
BOOL protocol_isEqual(Protocol *protocol, Protocol *other);
Protocol * __unsafe_unretained *protocol_copyProtocolList(Protocol *protocol, unsigned int *count);
struct objc_method_description protocol_getMethodDescription(Protocol *protocol, SEL selector, BOOL required, BOOL instance);
struct objc_method_description *protocol_copyMethodDescriptionList(Protocol *protocol, BOOL required, BOOL instance,
                                                                    unsigned int *count);
objc_property_t protocol_getProperty(Protocol *protocol, const char *name, BOOL required, BOOL instance);
objc_property_t *protocol_copyPropertyList(Protocol *protocol, unsigned int *count);
objc_property_t *protocol_copyPropertyList2(Protocol *protocol, unsigned int *count, BOOL required, BOOL instance);
IMP imp_implementationWithBlock(id block);
id imp_getBlock(IMP imp);
BOOL imp_removeBlock(IMP imp);
void objc_setForwardHandler(void *handler, void *stretHandler);
void objc_enumerationMutation(id object);
void objc_setEnumerationMutationHandler(void (*handler)(id));
void objc_setAssociatedObject(id object, const void *key, id value, objc_AssociationPolicy policy);
id objc_getAssociatedObject(id object, const void *key);
void objc_removeAssociatedObjects(id object);
id objc_initWeak(id *location, id object);
id objc_storeWeak(id *location, id object);
id objc_initWeakOrNil(id *location, id object);
id objc_storeWeakOrNil(id *location, id object);
id objc_loadWeak(id *location);
id objc_loadWeakRetained(id *location);
void objc_copyWeak(id *destination, id *source);
void objc_moveWeak(id *destination, id *source);
void objc_destroyWeak(id *location);
#ifdef __cplusplus
}
#endif
#endif
