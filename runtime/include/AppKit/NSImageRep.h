#ifndef ALCHEMY_APPKIT_NSIMAGEREP_H
#define ALCHEMY_APPKIT_NSIMAGEREP_H
#include "NSGraphics.h"

#ifdef __OBJC__
@class NSGraphicsContext;
typedef NSString *NSImageHintKey;
@interface NSImageRep : NSObject <NSCopying>
@property NSSize size;
@property NSInteger pixelsWide, pixelsHigh, bitsPerSample;
@property (getter=hasAlpha) BOOL alpha;
@property (getter=isOpaque) BOOL opaque;
@property (copy) NSColorSpaceName colorSpaceName;
- (CGImageRef)CGImageForProposedRect:(NSRect *)rect context:(NSGraphicsContext *)context
                                hints:(NSDictionary<NSImageHintKey, id> *)hints;
- (BOOL)draw;
- (BOOL)drawAtPoint:(NSPoint)point;
- (BOOL)drawInRect:(NSRect)rect;
- (BOOL)drawInRect:(NSRect)dst fromRect:(NSRect)src operation:(NSCompositingOperation)operation
          fraction:(CGFloat)fraction respectFlipped:(BOOL)flipped hints:(NSDictionary<NSImageHintKey, id> *)hints;
@end
#endif
#endif
