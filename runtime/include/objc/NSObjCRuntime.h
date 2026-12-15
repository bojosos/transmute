#ifndef _OBJC_NSOBJCRUNTIME_H_
#define _OBJC_NSOBJCRUNTIME_H_
#include "objc.h"

/* Keep these definitions compatible with Foundation/NSObjCRuntime.h in
   either include order, without pulling Foundation into a libobjc client. */
#ifndef NSINTEGER_DEFINED
#define NSINTEGER_DEFINED 1
typedef long NSInteger;
typedef unsigned long NSUInteger;
#define NSIntegerMax __LONG_MAX__
#define NSIntegerMin (-NSIntegerMax - 1L)
#define NSUIntegerMax (2UL * NSIntegerMax + 1UL)
#endif
#ifndef NS_DESIGNATED_INITIALIZER
#define NS_DESIGNATED_INITIALIZER __attribute__((objc_designated_initializer))
#endif
#endif
