#ifndef _OBJC_PROTOCOL_H_
#define _OBJC_PROTOCOL_H_
#if defined(__OBJC__) && !__has_feature(modules)
#include "NSObject.h"
@interface Protocol : NSObject
@end
#else
#include "runtime.h"
#endif
#endif
