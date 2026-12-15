#ifndef _OBJC_ABI_H
#define _OBJC_ABI_H
#include "message.h"

#ifdef __cplusplus
extern "C" {
#endif
/* Super2 starts the lookup above the class in objc_super. */
id objc_msgSendSuper2(struct objc_super *receiver, SEL selector, ...);
id objc_getProperty(id receiver, SEL selector, ptrdiff_t offset, BOOL atomic);
void objc_setProperty(id receiver, SEL selector, ptrdiff_t offset, id value, BOOL atomic, signed char copy);
void objc_setProperty_atomic(id receiver, SEL selector, id value, ptrdiff_t offset);
void objc_setProperty_nonatomic(id receiver, SEL selector, id value, ptrdiff_t offset);
void objc_setProperty_atomic_copy(id receiver, SEL selector, id value, ptrdiff_t offset);
void objc_setProperty_nonatomic_copy(id receiver, SEL selector, id value, ptrdiff_t offset);
#ifdef __cplusplus
}
#endif
#endif
