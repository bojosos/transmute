#ifndef ALCHEMY_APPLESCRIPTOBJC_H
#define ALCHEMY_APPLESCRIPTOBJC_H

#import <Foundation/Foundation.h>

#ifdef __OBJC__
// Alchemy can load the framework and inspect bundle resources. Encountering
// an AppleScript resource reports an unsupported operation.
@interface NSBundle (AppleScriptObjC)
- (void)loadAppleScriptObjectiveCScripts;
@end
#endif

#endif
