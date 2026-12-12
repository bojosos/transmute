#ifndef ALCHEMY_IMAGEIO_H
#define ALCHEMY_IMAGEIO_H
#include "../CoreGraphics/CoreGraphics.h"
typedef struct CGImageSource *CGImageSourceRef;
typedef struct CGImageDestination *CGImageDestinationRef;
typedef int32_t CGImageSourceStatus;
enum { kCGImageStatusComplete = 0, kCGImageStatusIncomplete = -1, kCGImageStatusReadingHeader = -2,
       kCGImageStatusUnknownType = -3, kCGImageStatusInvalidData = -4, kCGImageStatusUnexpectedEOF = -5 };
#ifdef __cplusplus
extern "C" {
#endif
extern const CFStringRef kCGImagePropertyPixelWidth, kCGImagePropertyPixelHeight, kCGImagePropertyOrientation;
extern const CFStringRef kCGImagePropertyDPIWidth, kCGImagePropertyDPIHeight, kCGImagePropertyDepth;
extern const CFStringRef kCGImagePropertyHasAlpha, kCGImagePropertyProfileName, kCGImagePropertyFileSize;
extern const CFStringRef kCGImagePropertyColorModel, kCGImagePropertyColorModelRGB;
extern const CFStringRef kCGImagePropertyGIFDictionary, kCGImagePropertyGIFDelayTime, kCGImagePropertyGIFUnclampedDelayTime;
extern const CFStringRef kCGImageSourceShouldCache, kCGImageSourceThumbnailMaxPixelSize;
extern const CFStringRef kCGImageSourceCreateThumbnailFromImageIfAbsent;
extern const CFStringRef kCGImageSourceCreateThumbnailFromImageAlways, kCGImageSourceCreateThumbnailWithTransform;
extern const CFStringRef kCGImageDestinationLossyCompressionQuality;
CFTypeID CGImageSourceGetTypeID(void);
CFArrayRef CGImageSourceCopyTypeIdentifiers(void);
CGImageSourceRef CGImageSourceCreateWithData(CFDataRef data, CFDictionaryRef options);
CGImageSourceRef CGImageSourceCreateWithDataProvider(CGDataProviderRef provider, CFDictionaryRef options);
CGImageSourceRef CGImageSourceCreateWithURL(CFURLRef url, CFDictionaryRef options);
CGImageSourceRef CGImageSourceCreateIncremental(CFDictionaryRef options);
void CGImageSourceUpdateData(CGImageSourceRef source, CFDataRef data, bool finalData);
void CGImageSourceUpdateDataProvider(CGImageSourceRef source, CGDataProviderRef provider, bool finalData);
size_t CGImageSourceGetCount(CGImageSourceRef source);
CFStringRef CGImageSourceGetType(CGImageSourceRef source);
CGImageSourceStatus CGImageSourceGetStatus(CGImageSourceRef source);
CGImageSourceStatus CGImageSourceGetStatusAtIndex(CGImageSourceRef source, size_t index);
CFDictionaryRef CGImageSourceCopyProperties(CGImageSourceRef source, CFDictionaryRef options);
CGImageRef CGImageSourceCreateImageAtIndex(CGImageSourceRef source, size_t index, CFDictionaryRef options);
CGImageRef CGImageSourceCreateThumbnailAtIndex(CGImageSourceRef source, size_t index, CFDictionaryRef options);
CFDictionaryRef CGImageSourceCopyPropertiesAtIndex(CGImageSourceRef source, size_t index, CFDictionaryRef options);
CFTypeID CGImageDestinationGetTypeID(void);
CFArrayRef CGImageDestinationCopyTypeIdentifiers(void);
CGImageDestinationRef CGImageDestinationCreateWithData(CFMutableDataRef data, CFStringRef type, size_t count,
                                                       CFDictionaryRef options);
CGImageDestinationRef CGImageDestinationCreateWithURL(CFURLRef url, CFStringRef type, size_t count,
                                                      CFDictionaryRef options);
CGImageDestinationRef CGImageDestinationCreateWithDataConsumer(CGDataConsumerRef consumer, CFStringRef type,
                                                               size_t count, CFDictionaryRef options);
void CGImageDestinationAddImage(CGImageDestinationRef destination, CGImageRef image, CFDictionaryRef properties);
void CGImageDestinationAddImageFromSource(CGImageDestinationRef destination, CGImageSourceRef source,
                                          size_t index, CFDictionaryRef properties);
void CGImageDestinationSetProperties(CGImageDestinationRef destination, CFDictionaryRef properties);
bool CGImageDestinationFinalize(CGImageDestinationRef destination);
#ifdef __cplusplus
}
#endif
#endif
