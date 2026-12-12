#ifndef ALCHEMY_APPKIT_NSCOLORSPACE_H
#define ALCHEMY_APPKIT_NSCOLORSPACE_H
#include "NSGraphics.h"

typedef NSInteger NSColorSpaceModel;
enum {
    NSColorSpaceModelUnknown = -1, NSColorSpaceModelGray = 0,
    NSColorSpaceModelRGB = 1, NSColorSpaceModelCMYK = 2
};
#ifdef __OBJC__
@interface NSColorSpace : NSObject
+ (NSColorSpace *)sRGBColorSpace;
+ (NSColorSpace *)genericRGBColorSpace;
+ (NSColorSpace *)deviceRGBColorSpace;
+ (NSColorSpace *)extendedSRGBColorSpace;
+ (NSColorSpace *)displayP3ColorSpace;
@property (readonly) NSColorSpaceModel colorSpaceModel;
@property (readonly) NSInteger numberOfColorComponents;
@property (readonly) NSData *ICCProfileData;
@property (readonly) CGColorSpaceRef CGColorSpace;
@property (readonly) NSString *localizedName;
@end
#endif
#endif
