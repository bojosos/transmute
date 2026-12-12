// The linker receives no explicit framework names for this guest. Each
// @import must find the SDK module and supply its link dependencies.
@import Cocoa;
@import ObjectiveC;
@import Dispatch;
@import Mach;
@import Accelerate;
@import CoreMedia;
@import CoreVideo;
@import CoreServices;
@import CommonCrypto;
@import Security;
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
        if (CMTimeCompare(CMTimeMake(1, 2), CMTimeMake(2, 4)) || !CVPixelBufferGetTypeID()) return 5;
        const double pair[] = {3, 4};
        if (cblas_ddot(2, pair, 1, pair, 1) != 25) return 6;
        mach_timebase_info_data_t clock;
        if (mach_timebase_info(&clock) != KERN_SUCCESS || !clock.denom) return 7;
        LangCode language = -1;
        RegionCode region = -1;
        if (LocaleStringToLangAndRegionCodes("bg-BG", &language, &region) || language != 44 || region != 72) return 8;
        if (LocaleStringToLangAndRegionCodes(NULL, &language, NULL) != -50 || language != 44) return 9;
        unsigned char digest[CC_SHA256_DIGEST_LENGTH];
        if (CC_SHA256("abc", 3, digest) != digest || digest[0] != 0xba) return 10;
        SecPolicyRef policy = SecPolicyCreateBasicX509();
        if (!policy || CFGetTypeID(policy) != SecPolicyGetTypeID()) return 11;
        CFRelease(policy);
        puts("SDK modules passed");
    }
    return 0;
}
