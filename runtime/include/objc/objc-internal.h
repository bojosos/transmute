#ifndef _OBJC_INTERNAL_H
#define _OBJC_INTERNAL_H
#include <objc/runtime.h>
#include <objc/objc-sync.h>

/* Compiler entry points and root-class operations provided by Alchemy. */
#ifdef __cplusplus
extern "C" {
#endif

id objc_alloc(Class cls);
id objc_allocWithZone(Class cls);
id objc_alloc_init(Class cls);
id objc_opt_new(Class cls);
id objc_opt_self(id object);
Class objc_opt_class(id object);
BOOL objc_opt_respondsToSelector(id object, SEL selector);
BOOL objc_opt_isKindOfClass(id object, Class cls);

void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *token);
id objc_retain(id object);
void objc_release(id object);
id objc_autorelease(id object);
id objc_retainAutorelease(id object);
id objc_retainAutoreleasedReturnValue(id object);
id objc_retainAutoreleaseReturnValue(id object);
id objc_autoreleaseReturnValue(id object);
id objc_claimAutoreleasedReturnValue(id object);
id objc_unsafeClaimAutoreleasedReturnValue(id object);
void objc_storeStrong(id *location, id object);

id _objc_rootAlloc(Class cls);
id _objc_rootAllocWithZone(Class cls, objc_zone_t zone);
id _objc_rootInit(id object);
id _objc_rootRetain(id object);
bool _objc_rootTryRetain(id object);
uintptr_t _objc_rootRetainCount(id object);
id _objc_rootAutorelease(id object);
void _objc_rootRelease(id object);
bool _objc_rootIsDeallocating(id object);
void _objc_rootDealloc(id object);
uintptr_t _objc_rootHash(id object);
objc_zone_t _objc_rootZone(id object);
void _objc_setClassCopyFixupHandler(void (*handler)(Class source, Class copy));
void _objc_flush_caches(Class cls);

#ifdef __cplusplus
}
#endif
#endif
