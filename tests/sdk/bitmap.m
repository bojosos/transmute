#import <AppKit/NSBitmapImageRep.h>
#import <AppKit/NSColor.h>
#import <AppKit/NSGraphicsContext.h>
#import <AppKit/NSImage.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static NSBitmapImageRep *new_bitmap(unsigned char **planes, NSInteger row, NSInteger bpp) {
    return [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:planes pixelsWide:4 pixelsHigh:2
        bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace
        bitmapFormat:0 bytesPerRow:row bitsPerPixel:bpp];
}

static BOOL check_pixels(NSBitmapImageRep *rep) {
    if (rep.pixelsWide != 4 || rep.pixelsHigh != 2 || rep.samplesPerPixel != 4) return NO;
    for (NSInteger y = 0; y < 2; ++y) {
        for (NSInteger x = 0; x < 4; ++x) {
            NSUInteger p[4] = {0};
            [rep getPixel:p atX:x y:y];
            if (p[0] != (x < 2 ? 255u : 0u) || p[1] || p[2] != (x < 2 ? 0u : 255u) || p[3] != 255) return NO;
        }
    }
    return YES;
}

int main(void) {
    unsigned char storage[40];
    memset(storage, 0x5a, sizeof storage);
    unsigned char *planes[5] = {storage};
    @autoreleasepool {
        NSBitmapImageRep *rep = new_bitmap(planes, 20, 0);
        unsigned char *out[5] = {0};
        [rep getBitmapDataPlanes:out];
        if (rep.bitmapData != storage || out[0] != storage || rep.bytesPerPlane != 40 ||
            rep.bytesPerRow != 20 || rep.bitsPerPixel != 32 || rep.bitsPerSample != 8 ||
            !rep.hasAlpha || rep.isPlanar || rep.numberOfPlanes != 1) return 1;
        NSUInteger sample[4] = {10, 20, 30, 255};
        [rep setPixel:sample atX:3 y:1];
        if (memcmp(storage + 32, "\x0a\x14\x1e\xff", 4)) return 2;

        NSColorSpace *space = [NSColorSpace sRGBColorSpace];
        if (space.colorSpaceModel != NSColorSpaceModelRGB || space.numberOfColorComponents != 3 ||
            space.ICCProfileData.length < 128 || memcmp((const char *)space.ICCProfileData.bytes + 36, "acsp", 4)) return 3;
        CGFloat components[] = {1, 0, 0, 1};
        NSColor *red = [NSColor colorWithColorSpace:space components:components count:4];
        CGFloat r = 0, g = 1, b = 1, a = 0;
        [red getRed:&r green:&g blue:&b alpha:&a];
        if (r != 1 || g || b || a != 1 || red.numberOfComponents != 4) return 4;

        NSGraphicsContext *previous = [NSGraphicsContext currentContext];
        NSGraphicsContext *gc = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
        if (!gc || gc.isDrawingToScreen || gc.isFlipped || CGBitmapContextGetBytesPerRow(gc.CGContext) != 20) return 5;
        [NSGraphicsContext saveGraphicsState];
        [NSGraphicsContext setCurrentContext:gc];
        gc.shouldAntialias = NO;
        gc.imageInterpolation = NSImageInterpolationNone;
        if (gc.shouldAntialias || gc.imageInterpolation != NSImageInterpolationNone) return 6;
        [red setFill];
        [gc saveGraphicsState];
        NSRectClip(NSMakeRect(2, 0, 2, 2));
        [[NSColor blueColor] setFill];
        NSRectFillUsingOperation(NSMakeRect(0, 0, 4, 2), NSCompositingOperationCopy);
        [gc restoreGraphicsState];
        NSRectFill(NSMakeRect(0, 0, 2, 2));
        [gc flushGraphics];
        [NSGraphicsContext restoreGraphicsState];
        if ([NSGraphicsContext currentContext] != previous || !check_pixels(rep)) return 7;
        if (memcmp(storage + 16, "ZZZZ", 4) || memcmp(storage + 36, "ZZZZ", 4)) return 8;

        NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:[NSDictionary dictionary]];
        if (png.length < 8 || memcmp(png.bytes, "\x89PNG\r\n\x1a\n", 8)) return 9;
        NSBitmapImageRep *decoded = [NSBitmapImageRep imageRepWithData:png];
        if (!check_pixels(decoded) || CGImageGetWidth(decoded.CGImage) != 4) return 10;
        NSImage *image = [[NSImage alloc] initWithData:png];
        if (!image.isValid || image.representations.count != 1 || image.representations.firstObject.pixelsHigh != 2) return 11;
        [image release];

        // The metadata setters may shrink and restore a bitmap, but cannot
        // grow a row, plane, or sample past its backing storage.
        rep.pixelsWide = 6;
        rep.pixelsHigh = 3;
        rep.bitsPerSample = 16;
        if (rep.pixelsWide != 4 || rep.pixelsHigh != 2 || rep.bitsPerSample != 8) return 18;
        rep.pixelsWide = 3;
        rep.pixelsHigh = 1;
        if (rep.pixelsWide != 3 || rep.pixelsHigh != 1 || rep.bytesPerPlane != 20) return 19;
        NSBitmapImageRep *copy = [rep copy];
        copy.pixelsHigh = 2;
        if (copy.pixelsHigh != 1 || copy.bitmapData == storage || memcmp(copy.bitmapData, storage, 20)) return 20;
        [copy release];
        rep.pixelsWide = 4;
        rep.pixelsHigh = 2;
        if (!check_pixels(rep)) return 21;
        [rep release];

        // Supply storage so the constructor alone exercises the layout checks.
        // No accesses or allocations should occur for impossible pixel or row sizes.
        if (new_bitmap(planes, 15, 32)) return 12;
        if (new_bitmap(planes, -1, 0)) return 13;
        if (new_bitmap(planes, 20, 24)) return 14;
        if (new_bitmap(planes, INT64_MAX, 32)) return 15;
        if (new_bitmap(planes, 0, INT64_MAX)) return 16;
        NSBitmapImageRep *automatic = new_bitmap(NULL, 0, 0);
        if (!automatic.bitmapData || automatic.bytesPerRow < 16 || automatic.bitsPerPixel != 32) return 17;
        [automatic release];
        if ([[NSBitmapImageRep alloc] initWithBitmapDataPlanes:planes pixelsWide:1 pixelsHigh:1
            bitsPerSample:INT64_MAX samplesPerPixel:4 hasAlpha:YES isPlanar:NO
            colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0]) return 22;
    }
    puts("SDK AppKit bitmap passed");
    return 0;
}
