// The linker receives no explicit framework names for this guest. Each
// @import must find the SDK module and supply its link dependencies.
@import Cocoa;
@import ObjectiveC;
@import Dispatch;
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        __block int calls = 0;
        dispatch_once_t once = 0;
        dispatch_once(&once, ^{ ++calls; });
        dispatch_once(&once, ^{ ++calls; });
        NSButton *button = [NSButton buttonWithTitle:@"Save" target:nil action:NULL];
        if (calls != 1 || !button || ![button.title isEqualToString:@"Save"]) return 1;
        if (objc_getClass("NSButton") != button.class) return 2;
        if (CFDictionaryGetCount((__bridge CFDictionaryRef)@{}) != 0) return 3;
        if (!CGRectEqualToRect(NSMakeRect(1,2,3,4), CGRectMake(1,2,3,4))) return 4;
        puts("SDK modules passed");
    }
    return 0;
}
