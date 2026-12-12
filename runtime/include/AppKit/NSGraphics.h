#ifndef ALCHEMY_APPKIT_NSGRAPHICS_H
#define ALCHEMY_APPKIT_NSGRAPHICS_H
#include "../Foundation/Foundation.h"

typedef NSUInteger NSCompositingOperation;
enum {
    NSCompositingOperationClear = 0, NSCompositingOperationCopy = 1,
    NSCompositingOperationSourceOver = 2, NSCompositingOperationSourceIn = 3,
    NSCompositingOperationSourceOut = 4, NSCompositingOperationSourceAtop = 5,
    NSCompositingOperationDestinationOver = 6, NSCompositingOperationDestinationIn = 7,
    NSCompositingOperationDestinationOut = 8, NSCompositingOperationDestinationAtop = 9,
    NSCompositingOperationXOR = 10, NSCompositingOperationPlusDarker = 11,
    NSCompositingOperationPlusLighter = 13,
    NSCompositeClear = NSCompositingOperationClear, NSCompositeCopy = NSCompositingOperationCopy,
    NSCompositeSourceOver = NSCompositingOperationSourceOver
};
typedef NSUInteger NSImageInterpolation;
enum {
    NSImageInterpolationDefault = 0, NSImageInterpolationNone = 1,
    NSImageInterpolationLow = 2, NSImageInterpolationHigh = 3, NSImageInterpolationMedium = 4
};

FOUNDATION_EXPORT void NSRectFill(NSRect rect);
FOUNDATION_EXPORT void NSRectFillUsingOperation(NSRect rect, NSCompositingOperation operation);
FOUNDATION_EXPORT void NSRectFillList(const NSRect *rects, NSInteger count);
FOUNDATION_EXPORT void NSRectFillListUsingOperation(const NSRect *rects, NSInteger count, NSCompositingOperation operation);
FOUNDATION_EXPORT void NSRectClip(NSRect rect);
FOUNDATION_EXPORT void NSRectClipList(const NSRect *rects, NSInteger count);
FOUNDATION_EXPORT void NSFrameRect(NSRect rect);
FOUNDATION_EXPORT void NSFrameRectWithWidth(NSRect rect, CGFloat width);

#ifdef __OBJC__
typedef NSString *NSColorSpaceName;
FOUNDATION_EXPORT NSColorSpaceName const NSDeviceRGBColorSpace;
FOUNDATION_EXPORT NSColorSpaceName const NSCalibratedRGBColorSpace;
FOUNDATION_EXPORT NSColorSpaceName const NSDeviceWhiteColorSpace;
FOUNDATION_EXPORT NSColorSpaceName const NSCalibratedWhiteColorSpace;
#endif
#endif
