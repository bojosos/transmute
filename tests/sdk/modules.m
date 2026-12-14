// The linker receives no explicit framework names for this guest. Each
// @import must find the SDK module and supply its link dependencies.
@import Cocoa;
@import AppleScriptObjC;
@import ObjectiveC;
@import Dispatch;
@import Mach;
@import Accelerate;
@import CoreMedia;
@import CoreVideo;
@import CoreServices;
@import CommonCrypto;
@import Security;
#include <dlfcn.h>
#include <mach-o/dyld_priv.h>
#include <stdio.h>
#include <string.h>

// A category-only framework must link without borrowing NSBundle's class
// symbol. Its short and versioned names and the method IMP share an image.
static int script_framework(void) {
    const char *path = "/System/Library/Frameworks/AppleScriptObjC.framework/Versions/A/AppleScriptObjC";
    NSBundle *bundle = [NSBundle bundleWithPath:@"/System/Library/Frameworks/AppleScriptObjC.framework"];
    if (![[bundle executablePath] isEqualToString:[NSString stringWithUTF8String:path]] ||
        ![bundle load] || ![bundle isLoaded]) return 12;
    void *handle = dlopen("/System/Library/Frameworks/AppleScriptObjC.framework/AppleScriptObjC", RTLD_LOCAL | RTLD_NOW);
    if (!handle) return 13;
    const struct mach_header *header = _dyld_get_dlopen_image_header(handle);
    Method method = class_getInstanceMethod([NSBundle class], @selector(loadAppleScriptObjectiveCScripts));
    const char *types = method ? method_getTypeEncoding(method) : NULL;
    if (!header || !types || types[0] != 'v') return 14;
    Dl_info info;
    if (!dladdr((const void *)method_getImplementation(method), &info) ||
        info.dli_fbase != header || !info.dli_fname || strcmp(info.dli_fname, path)) return 15;
    [[NSBundle mainBundle] loadAppleScriptObjectiveCScripts];
    if (dlclose(handle) || ![bundle unload]) return 16;
    return 0;
}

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
        int status = script_framework();
        if (status) return status;
        puts("SDK modules passed");
    }
    return 0;
}
