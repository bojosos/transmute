#ifndef ALCHEMY_OBJC_ABI_H
#define ALCHEMY_OBJC_ABI_H
#include "objc.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif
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
