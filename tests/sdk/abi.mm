#import <AppKit/NSButton.h>
#import <Cocoa/Cocoa.h>
#import <MetalKit/MetalKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <simd/simd.h>
#include <stdio.h>

static_assert(sizeof(BOOL) == 1 && sizeof(NSInteger) == 8 && sizeof(NSUInteger) == 8);
static_assert(sizeof(CGFloat) == 8 && sizeof(NSLayoutPriority) == 4);
static_assert(sizeof(NSPoint) == 16 && sizeof(NSSize) == 16 && sizeof(NSRect) == 32);
static_assert(offsetof(NSRect, size) == 16 && alignof(NSRect) == 8);
static_assert(sizeof(NSRange) == 16 && offsetof(NSRange, length) == 8);
static_assert(sizeof(NSOperatingSystemVersion) == 24 && sizeof(NSFastEnumerationState) == 64);
static_assert(offsetof(NSFastEnumerationState, mutationsPtr) == 16);
static_assert(sizeof(objc_super) == 16 && sizeof(NSEventMask) == 8);
static_assert(sizeof(MTLSize) == 24 && sizeof(MTLClearColor) == 32);
static_assert(sizeof(simd_float3) == 16 && alignof(simd_float3) == 16);
static_assert(sizeof(vector_ulong2) == 16 && __is_same(vector_ulong2, simd_ulong2));
static_assert(NSNotFound == 0x7fffffffffffffffL && NSControlStateValueMixed == -1);
static_assert(NSButtonTypeSwitch == 3 && NSButtonTypeMomentaryPushIn == 7);
static_assert(NSTextAlignmentCenter == 1 && NSTextAlignmentRight == 2);
static_assert(NSWindowStyleMaskResizable == 8 && NSEventMaskKeyDown == 1024);
static_assert(__is_same(decltype([((NSButton *)nil) title]), NSString *));
static_assert(__is_same(decltype([((NSButton *)nil) state]), NSInteger));
static_assert(__is_same(decltype([((NSView *)nil) frame]), CGRect));
static_assert(__is_same(decltype([((NSSlider *)nil) doubleValue]), double));
static_assert(__is_same(decltype([((NSLayoutConstraint *)nil) priority]), float));
static_assert(__is_same(decltype([((NSSavePanel *)nil) allowedContentTypes]), NSArray<UTType *> *));

int main() {
    vector_ulong2 keys = {1, 0x100000001UL};
    simd_int3 mask = {-1, 1, -1};
    if (!vector_all(keys == keys.yx.yx) || vector_any(keys == keys.yx) ||
        simd_all(mask) || !simd_any(mask)) return 50;
    @autoreleasepool {
        Class buttonClass = NSClassFromString(@"NSButton");
        SEL title = sel_registerName("title");
        if (!buttonClass || buttonClass != objc_getClass("NSButton") ||
            !class_getInstanceMethod(buttonClass, title)) return 1;
        NSButton *button = [NSButton buttonWithTitle:@"Render" target:nil action:nullptr];
        using TitleGetter = NSString *(*)(id, SEL);
        NSString *text = reinterpret_cast<TitleGetter>(objc_msgSend)(button, title);
        if (![text isEqualToString:@"Render"]) return 2;
        static dispatch_once_t once;
        static int count;
        for (int i = 0; i < 2; i++) dispatch_once(&once, ^{ ++count; });
        if (count != 1) return 3;
        puts("SDK ABI passed");
    }
    return 0;
}
