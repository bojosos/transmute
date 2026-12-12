#include <CoreGraphics/CGBitmapContext.h>
#include <CoreGraphics/CGDataConsumer.h>
#include <CoreGraphics/CGDataProvider.h>
#include <CoreGraphics/CGImage.h>
#include <ImageIO/CGImageDestination.h>
#include <ImageIO/CGImageProperties.h>
#include <ImageIO/CGImageSource.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(CGDataProviderDirectCallbacks) == 40 &&
               offsetof(CGDataProviderDirectCallbacks, getBytesAtPosition) == 24, "arm64 direct provider");
_Static_assert(sizeof(CGDataConsumerCallbacks) == 16, "arm64 consumer");

struct Stream {
    unsigned char bytes[4096];
    size_t size, capacity;
    unsigned releases, badPointers, reads;
};

static void release_stream(void *info) { ++((struct Stream *)info)->releases; }

static size_t write_chunk(void *info, const void *buffer, size_t count) {
    struct Stream *stream = info;
    if (count > 17) count = 17;
    if (count > stream->capacity - stream->size) count = stream->capacity - stream->size;
    memcpy(stream->bytes + stream->size, buffer, count);
    stream->size += count;
    return count;
}

static bool encode(CGImageRef image, struct Stream *stream) {
    const CGDataConsumerCallbacks callbacks = {write_chunk, release_stream};
    CGDataConsumerRef consumer = CGDataConsumerCreate(stream, &callbacks);
    CGImageDestinationRef dest = CGImageDestinationCreateWithDataConsumer(consumer, CFSTR("public.png"), 1, NULL);
    CGDataConsumerRelease(consumer);
    if (!dest) return false;
    CGImageDestinationAddImage(dest, image, NULL);
    bool ok = CGImageDestinationFinalize(dest);
    CFRelease(dest);
    return ok;
}

/* Decline a contiguous view. Only positional reads can supply the file. */
static const void *no_pointer(void *info) { (void)info; return NULL; }
static void release_pointer(void *info, const void *pointer) {
    (void)pointer;
    ++((struct Stream *)info)->badPointers;
}
static size_t read_chunk(void *info, void *buffer, off_t position, size_t count) {
    struct Stream *stream = info;
    if (position < 0 || (size_t)position >= stream->size) return 0;
    if (count > 13) count = 13;
    if (count > stream->size - (size_t)position) count = stream->size - (size_t)position;
    memcpy(buffer, stream->bytes + position, count);
    ++stream->reads;
    return count;
}

static bool property(CFDictionaryRef dict, CFStringRef key, CFIndex expected) {
    CFNumberRef value = dict ? CFDictionaryGetValue(dict, key) : NULL;
    CFIndex result = 0;
    return value && CFNumberGetValue(value, kCFNumberCFIndexType, &result) && result == expected;
}

int main(void) {
    unsigned char pixels[2][20] = {0}; /* Four RGBA pixels plus row padding. */
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(pixels, 4, 2, 8, 20, rgb, kCGImageAlphaPremultipliedLast);
    if (!ctx || CGBitmapContextGetBitsPerComponent(ctx) != 8 || CGBitmapContextGetBitsPerPixel(ctx) != 32 ||
        CGBitmapContextGetAlphaInfo(ctx) != kCGImageAlphaPremultipliedLast ||
        CGColorSpaceGetNumberOfComponents(CGBitmapContextGetColorSpace(ctx)) != 3) return 1;
    CGContextSetRGBFillColor(ctx, 1, 0, 0, 1);
    CGContextFillRect(ctx, CGRectMake(0, 0, 2, 2));
    CGContextSetRGBFillColor(ctx, 0, 0, 1, 1);
    CGContextFillRect(ctx, CGRectMake(2, 0, 2, 2));
    CGImageRef image = CGBitmapContextCreateImage(ctx);
    CGContextClearRect(ctx, CGRectMake(0, 0, 4, 2));
    if (!image || pixels[0][0] || CGImageGetBytesPerRow(image) != 20) return 2;
    struct Stream full = {.capacity = sizeof(full.bytes)}, shortFile = {.capacity = 8};
    if (!encode(image, &full) || full.releases != 1 || full.size <= 17 ||
        memcmp(full.bytes, "\211PNG\r\n\032\n", 8)) return 3;
    if (encode(image, &shortFile) || shortFile.size != 8 || shortFile.releases != 1) return 4;
    CGImageRelease(image);

    const CGDataProviderDirectCallbacks reader = {0, no_pointer, release_pointer, read_chunk, release_stream};
    CGDataProviderRef provider = CGDataProviderCreateDirect(&full, (off_t)full.size, &reader);
    if (!provider || CGDataProviderGetInfo(provider) != &full) return 5;
    CFDataRef copy = CGDataProviderCopyData(provider);
    if (!copy || CFDataGetLength(copy) != (CFIndex)full.size || memcmp(CFDataGetBytePtr(copy), full.bytes, full.size) ||
        full.badPointers || full.reads < 2) return 6;
    CFRelease(copy);
    CGImageRef decoded = CGImageCreateWithPNGDataProvider(provider, NULL, false, kCGRenderingIntentPerceptual);
    if (!decoded || CGImageGetShouldInterpolate(decoded) || CGImageGetRenderingIntent(decoded) != kCGRenderingIntentPerceptual ||
        !CFEqual(CGImageGetUTType(decoded), CFSTR("public.png")) || CGImageCreateWithJPEGDataProvider(provider, NULL, false, 0)) return 7;
    CGImageRef crop = CGImageCreateWithImageInRect(decoded, CGRectMake(1, 0, 2, 2));
    CGImageRelease(decoded);
    if (!crop || CGImageGetWidth(crop) != 2 || CGImageGetHeight(crop) != 2 || CGImageGetBitsPerComponent(crop) != 8 ||
        CGImageGetBitsPerPixel(crop) != 32 || CGImageGetShouldInterpolate(crop) ||
        CGImageGetRenderingIntent(crop) != kCGRenderingIntentPerceptual) return 8;
    const unsigned char pair[] = {255, 0, 0, 255, 0, 0, 255, 255};
    CFDataRef raw = CGDataProviderCopyData(CGImageGetDataProvider(crop));
    if (!raw || CFDataGetLength(raw) != 16 || memcmp(CFDataGetBytePtr(raw), pair, 8) ||
        memcmp(CFDataGetBytePtr(raw) + 8, pair, 8)) return 9;
    CGDataProviderRef samples = CGDataProviderCreateWithCFData(raw);
    CFRelease(raw);
    CGImageRelease(crop);
    /* The final three CGImageCreate arguments travel on the Darwin arm64 stack. */
    CGImageRef rebuilt = CGImageCreate(2, 2, 8, 32, 8, rgb, kCGImageAlphaLast, samples,
                                       NULL, true, kCGRenderingIntentSaturation);
    CGDataProviderRelease(samples);
    if (!rebuilt || !CGImageGetShouldInterpolate(rebuilt) || CGImageGetAlphaInfo(rebuilt) != kCGImageAlphaLast ||
        CGImageGetRenderingIntent(rebuilt) != kCGRenderingIntentSaturation) return 15;
    CGImageRelease(rebuilt);

    CGImageSourceRef source = CGImageSourceCreateIncremental(NULL);
    CFDataRef prefix = CFDataCreate(NULL, full.bytes, 8);
    CGImageSourceUpdateData(source, prefix, false);
    CFRelease(prefix);
    if (CGImageSourceGetStatus(source) != kCGImageStatusIncomplete) return 10;
    CGImageSourceUpdateDataProvider(source, provider, true);
    CGDataProviderRelease(provider);
    if (full.releases != 2 || CGImageSourceGetStatusAtIndex(source, 0) != kCGImageStatusComplete ||
        CGImageSourceGetCount(source) != 1 || CGImageSourceCreateImageAtIndex(source, 1, NULL)) return 11;
    CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(source, 0, NULL);
    CFDictionaryRef file = CGImageSourceCopyProperties(source, NULL);
    if (!property(props, kCGImagePropertyPixelWidth, 4) || !property(props, kCGImagePropertyPixelHeight, 2) ||
        !property(file, kCGImagePropertyFileSize, (CFIndex)full.size)) return 12;
    CFRelease(file);
    CFRelease(props);
    int maxSize = 2;
    CFNumberRef limit = CFNumberCreate(NULL, kCFNumberIntType, &maxSize);
    const void *keys[] = {kCGImageSourceCreateThumbnailFromImageIfAbsent, kCGImageSourceThumbnailMaxPixelSize};
    const void *values[] = {kCFBooleanTrue, limit};
    CFDictionaryRef options = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);
    CGImageRef thumb = CGImageSourceCreateThumbnailAtIndex(source, 0, options);
    CFRelease(options);
    CFRelease(limit);
    CFRelease(source);
    if (!thumb || CGImageGetWidth(thumb) != 2 || CGImageGetHeight(thumb) != 1) return 13;
    CGContextSetInterpolationQuality(ctx, kCGInterpolationNone);
    CGContextDrawImage(ctx, CGRectMake(0, 0, 4, 2), thumb);
    if (CGContextGetInterpolationQuality(ctx) != kCGInterpolationNone ||
        memcmp(pixels[0], pair, 4) || memcmp(pixels[1] + 12, pair + 4, 4)) return 14;
    CGImageRelease(thumb);
    CGContextRelease(ctx);
    CGColorSpaceRelease(rgb);
    puts("SDK image pipeline passed");
    return 0;
}
