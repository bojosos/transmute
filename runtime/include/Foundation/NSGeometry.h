#ifndef ALCHEMY_NSGEOMETRY_H
#define ALCHEMY_NSGEOMETRY_H
#include "NSObjCRuntime.h"
#include "../CoreGraphics/CoreGraphics.h"

typedef CGPoint NSPoint;
typedef CGSize NSSize;
typedef CGRect NSRect;
typedef struct NSEdgeInsets { CGFloat top, left, bottom, right; } NSEdgeInsets;
static inline NSPoint NSMakePoint(CGFloat x, CGFloat y) { return CGPointMake(x, y); }
static inline NSSize NSMakeSize(CGFloat w, CGFloat h) { return CGSizeMake(w, h); }
static inline NSRect NSMakeRect(CGFloat x, CGFloat y, CGFloat w, CGFloat h) { return CGRectMake(x, y, w, h); }
static inline NSEdgeInsets NSEdgeInsetsMake(CGFloat top, CGFloat left, CGFloat bottom, CGFloat right) {
    NSEdgeInsets insets = {top, left, bottom, right};
    return insets;
}
static inline CGFloat NSMinX(NSRect r) { return r.origin.x; }
static inline CGFloat NSMinY(NSRect r) { return r.origin.y; }
static inline CGFloat NSMidX(NSRect r) { return r.origin.x + r.size.width / 2; }
static inline CGFloat NSMidY(NSRect r) { return r.origin.y + r.size.height / 2; }
static inline CGFloat NSMaxX(NSRect r) { return r.origin.x + r.size.width; }
static inline CGFloat NSMaxY(NSRect r) { return r.origin.y + r.size.height; }
static inline CGFloat NSWidth(NSRect r) { return r.size.width; }
static inline CGFloat NSHeight(NSRect r) { return r.size.height; }
FOUNDATION_EXPORT const NSPoint NSZeroPoint;
FOUNDATION_EXPORT const NSSize NSZeroSize;
FOUNDATION_EXPORT const NSRect NSZeroRect;
FOUNDATION_EXPORT NSRect NSInsetRect(NSRect r, CGFloat dx, CGFloat dy);
FOUNDATION_EXPORT NSRect NSOffsetRect(NSRect r, CGFloat dx, CGFloat dy);
FOUNDATION_EXPORT NSRect NSIntegralRect(NSRect r);
FOUNDATION_EXPORT NSRect NSIntersectionRect(NSRect a, NSRect b);
FOUNDATION_EXPORT NSRect NSUnionRect(NSRect a, NSRect b);
FOUNDATION_EXPORT BOOL NSIsEmptyRect(NSRect r);
FOUNDATION_EXPORT BOOL NSIntersectsRect(NSRect a, NSRect b);
FOUNDATION_EXPORT BOOL NSContainsRect(NSRect outer, NSRect inner);
FOUNDATION_EXPORT BOOL NSPointInRect(NSPoint p, NSRect r);
FOUNDATION_EXPORT BOOL NSMouseInRect(NSPoint p, NSRect r, BOOL flipped);
FOUNDATION_EXPORT BOOL NSEqualRects(NSRect a, NSRect b);
FOUNDATION_EXPORT BOOL NSEqualPoints(NSPoint a, NSPoint b);
FOUNDATION_EXPORT BOOL NSEqualSizes(NSSize a, NSSize b);
#ifdef __OBJC__
@class NSString;
FOUNDATION_EXPORT NSString *NSStringFromPoint(NSPoint p);
FOUNDATION_EXPORT NSString *NSStringFromSize(NSSize s);
FOUNDATION_EXPORT NSString *NSStringFromRect(NSRect r);
#endif
#endif
