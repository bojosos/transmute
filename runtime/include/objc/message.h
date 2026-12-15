#ifndef _OBJC_MESSAGE_H
#define _OBJC_MESSAGE_H
#include "runtime.h"
#ifndef OBJC_SUPER
#define OBJC_SUPER
struct objc_super { __unsafe_unretained id receiver; __unsafe_unretained Class super_class; };
#endif
#ifdef __cplusplus
extern "C" {
#endif
/* Cast to the exact method signature before calling, including any HFA result. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wincompatible-library-redeclaration"
void objc_msgSend(void);
id objc_msgSend_noarg(id self, SEL selector);
void objc_msgSendSuper(void);
void _objc_msgForward(void);
/* Cast with Method in place of SEL. The runtime supplies the method's selector. */
void method_invoke(void);
#pragma clang diagnostic pop
#ifdef __cplusplus
}
#endif
#endif
