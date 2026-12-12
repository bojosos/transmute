#ifndef ALCHEMY_APPKIT_NSBITMAPIMAGEREP_H
#define ALCHEMY_APPKIT_NSBITMAPIMAGEREP_H
#include "NSImageRep.h"
#include "NSColorSpace.h"

typedef NSUInteger NSBitmapImageFileType;
enum {
    NSBitmapImageFileTypeTIFF = 0, NSBitmapImageFileTypeBMP = 1, NSBitmapImageFileTypeGIF = 2,
    NSBitmapImageFileTypeJPEG = 3, NSBitmapImageFileTypePNG = 4,
    NSTIFFFileType = NSBitmapImageFileTypeTIFF, NSBMPFileType = NSBitmapImageFileTypeBMP,
    NSGIFFileType = NSBitmapImageFileTypeGIF, NSJPEGFileType = NSBitmapImageFileTypeJPEG,
    NSPNGFileType = NSBitmapImageFileTypePNG
};
typedef NSUInteger NSBitmapFormat;
enum {
    NSBitmapFormatAlphaFirst = 1 << 0, NSBitmapFormatAlphaNonpremultiplied = 1 << 1,
    NSAlphaFirstBitmapFormat = NSBitmapFormatAlphaFirst,
    NSAlphaNonpremultipliedBitmapFormat = NSBitmapFormatAlphaNonpremultiplied
};

#ifdef __OBJC__
typedef NSString *NSBitmapImageRepPropertyKey;
@interface NSBitmapImageRep : NSImageRep
+ (instancetype)imageRepWithData:(NSData *)data;
- (instancetype)initWithData:(NSData *)data;
- (instancetype)initWithCGImage:(CGImageRef)image;
- (instancetype)initWithBitmapDataPlanes:(unsigned char **)planes pixelsWide:(NSInteger)width
    pixelsHigh:(NSInteger)height bitsPerSample:(NSInteger)bits samplesPerPixel:(NSInteger)samples
    hasAlpha:(BOOL)alpha isPlanar:(BOOL)planar colorSpaceName:(NSColorSpaceName)name
    bytesPerRow:(NSInteger)row bitsPerPixel:(NSInteger)bpp;
- (instancetype)initWithBitmapDataPlanes:(unsigned char **)planes pixelsWide:(NSInteger)width
    pixelsHigh:(NSInteger)height bitsPerSample:(NSInteger)bits samplesPerPixel:(NSInteger)samples
    hasAlpha:(BOOL)alpha isPlanar:(BOOL)planar colorSpaceName:(NSColorSpaceName)name
    bitmapFormat:(NSBitmapFormat)format bytesPerRow:(NSInteger)row bitsPerPixel:(NSInteger)bpp;
@property (readonly) unsigned char *bitmapData;
@property (readonly) NSInteger bitsPerPixel, bytesPerRow, bytesPerPlane, samplesPerPixel, numberOfPlanes;
@property (readonly, getter=isPlanar) BOOL planar;
@property (readonly) NSBitmapFormat bitmapFormat;
@property (readonly) CGImageRef CGImage;
@property (readonly) NSColorSpace *colorSpace;
- (void)getBitmapDataPlanes:(unsigned char **)planes;
- (void)getPixel:(NSUInteger *)samples atX:(NSInteger)x y:(NSInteger)y;
- (void)setPixel:(NSUInteger *)samples atX:(NSInteger)x y:(NSInteger)y;
- (NSData *)representationUsingType:(NSBitmapImageFileType)type
                        properties:(NSDictionary<NSBitmapImageRepPropertyKey, id> *)properties;
- (NSData *)TIFFRepresentation;
@end
#endif
#endif
