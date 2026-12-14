#ifndef ALCHEMY_OBJC_MESSAGE_H
#define ALCHEMY_OBJC_MESSAGE_H
#include "objc.h"
struct objc_super { __unsafe_unretained id receiver; Class super_class; };
#ifdef __cplusplus
extern "C" {
#endif
/* Cast to the exact method signature before calling, including any HFA result. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wincompatible-library-redeclaration"
void objc_msgSend(void);
id objc_msgSend_noarg(id self, SEL selector);
void objc_msgSendSuper(void);
/* Cast with Method in place of SEL. The runtime supplies the method's selector. */
void method_invoke(void);
#pragma clang diagnostic pop
#ifdef __cplusplus
}
#endif
#endif
