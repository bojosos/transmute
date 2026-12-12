#ifndef ALCHEMY_APPLICATIONSERVICES_H
#define ALCHEMY_APPLICATIONSERVICES_H
#include "../CoreServices/CoreServices.h"
#include "../CoreGraphics/CoreGraphics.h"
#include "../CoreText/CoreText.h"
#include "../ImageIO/ImageIO.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef const struct __HIShape *HIShapeRef;
typedef struct __HIShape *HIMutableShapeRef;
HIShapeRef HIShapeCreateEmpty(void);
HIShapeRef HIShapeCreateWithRect(const CGRect *rect);
HIShapeRef HIShapeCreateCopy(HIShapeRef shape);
HIMutableShapeRef HIShapeCreateMutable(void);
HIMutableShapeRef HIShapeCreateMutableCopy(HIShapeRef shape);
HIShapeRef HIShapeCreateIntersection(HIShapeRef a, HIShapeRef b);
HIShapeRef HIShapeCreateUnion(HIShapeRef a, HIShapeRef b);
OSStatus HIShapeUnionWithRect(HIMutableShapeRef shape, const CGRect *rect);
OSStatus HIShapeOffset(HIMutableShapeRef shape, CGFloat dx, CGFloat dy);
OSStatus HIShapeDifference(HIShapeRef a, HIShapeRef b, HIMutableShapeRef result);
OSStatus HIShapeIntersect(HIShapeRef a, HIShapeRef b, HIMutableShapeRef result);
OSStatus HIShapeUnion(HIShapeRef a, HIShapeRef b, HIMutableShapeRef result);
CGRect *HIShapeGetBounds(HIShapeRef shape, CGRect *bounds);
Boolean HIShapeContainsPoint(HIShapeRef shape, const CGPoint *point);
Boolean HIShapeIntersectsRect(HIShapeRef shape, const CGRect *rect);
Boolean HIShapeIsRectangular(HIShapeRef shape);
Boolean HIShapeIsEmpty(HIShapeRef shape);
#ifdef __cplusplus
}
#endif
#endif
