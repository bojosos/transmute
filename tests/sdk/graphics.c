#include <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <Foundation/NSGeometry.h>
#include <objc/runtime.h>
#include <stdio.h>

_Static_assert(sizeof(CGAffineTransform) == 48, "arm64 transform uses indirect return");
_Static_assert(sizeof(SCNetworkReachabilityContext) == 40, "reachability callback context");
_Static_assert(sizeof(SCNetworkReachabilityFlags) == 4 && sizeof(OSStatus) == 4, "Darwin C scalars");

int main(void) {
    CGAffineTransform translation = CGAffineTransformMakeTranslation(4, -2);
    CGRect input = CGRectMake(0.5, 3, 10, 7);
    CGRect shifted = CGRectApplyAffineTransform(input, translation);
    if (!CGRectEqualToRect(shifted, CGRectMake(4.5, 1, 10, 7)) ||
        !CGRectEqualToRect(input, CGRectApplyAffineTransform(shifted, CGAffineTransformInvert(translation)))) return 1;

    unsigned char pixels[4 * 4 * 4] = {0};
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    CGContextRef context = CGBitmapContextCreate(pixels, 4, 4, 8, 16, rgb, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(rgb);
    if (!context) return 2;
    CGContextSetRGBFillColor(context, 1, 0, 0, 1);
    CGContextFillRect(context, CGRectMake(0, 0, 4, 4));
    CGImageRef image = CGBitmapContextCreateImage(context);
    if (!image || CGImageGetWidth(image) != 4 || CGImageGetHeight(image) != 4) return 3;
    CFMutableDataRef png = CFDataCreateMutable(NULL, 0);
    CGImageDestinationRef encoder = CGImageDestinationCreateWithData(png, kUTTypePNG, 1, NULL);
    if (!encoder) return 4;
    CGImageDestinationAddImage(encoder, image, NULL);
    if (!CGImageDestinationFinalize(encoder) || CFDataGetLength(png) < 8) return 5;
    CFRelease(encoder);
    CGImageRelease(image);
    CGContextRelease(context);
    if (pixels[0] != 255 || pixels[1] || pixels[2] || pixels[3] != 255) return 6;
    if (!UTTypeConformsTo(kUTTypePNG, kUTTypeImage)) return 7;
    CGImageSourceRef decoder = CGImageSourceCreateWithData(png, NULL);
    if (!decoder || CGImageSourceGetCount(decoder) != 1) return 8;
    CGImageRef decoded = CGImageSourceCreateImageAtIndex(decoder, 0, NULL);
    if (!decoded || CGImageGetWidth(decoded) != 4 || CGImageGetHeight(decoded) != 4) return 9;
    CGImageRelease(decoded);
    CFRelease(decoder);
    CFRelease(png);
    puts("SDK graphics passed");
    return 0;
}
