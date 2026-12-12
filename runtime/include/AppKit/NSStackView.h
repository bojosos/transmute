#ifndef ALCHEMY_NSSTACKVIEW_H
#define ALCHEMY_NSSTACKVIEW_H
#include "NSLayoutConstraint.h"
#ifdef __OBJC__
typedef NSInteger NSStackViewDistribution;
enum {
    NSStackViewDistributionGravityAreas = -1, NSStackViewDistributionFill = 0,
    NSStackViewDistributionFillEqually = 1, NSStackViewDistributionFillProportionally = 2,
    NSStackViewDistributionEqualSpacing = 3, NSStackViewDistributionEqualCentering = 4
};
typedef NSInteger NSStackViewGravity;
enum {
    NSStackViewGravityTop = 1, NSStackViewGravityLeading = 1, NSStackViewGravityCenter = 2,
    NSStackViewGravityBottom = 3, NSStackViewGravityTrailing = 3
};
typedef float NSStackViewVisibilityPriority;
#define NSStackViewVisibilityPriorityMustHold 1000.0f
#define NSStackViewVisibilityPriorityNotVisible 0.0f

@interface NSStackView : NSView
+ (instancetype)stackViewWithViews:(NSArray<NSView *> *)views;
@property NSUserInterfaceLayoutOrientation orientation;
@property NSLayoutAttribute alignment;
@property NSStackViewDistribution distribution;
@property CGFloat spacing;
@property NSEdgeInsets edgeInsets;
@property BOOL detachesHiddenViews;
@property (readonly) NSArray<NSView *> *arrangedSubviews;
@property (readonly) NSArray<NSView *> *views;
@property (readonly) NSArray<NSView *> *detachedViews;
- (void)addArrangedSubview:(NSView *)view;
- (void)insertArrangedSubview:(NSView *)view atIndex:(NSUInteger)index;
- (void)removeArrangedSubview:(NSView *)view;
- (void)addView:(NSView *)view inGravity:(NSStackViewGravity)gravity;
- (void)insertView:(NSView *)view atIndex:(NSUInteger)index inGravity:(NSStackViewGravity)gravity;
- (void)removeView:(NSView *)view;
- (void)setViews:(NSArray<NSView *> *)views inGravity:(NSStackViewGravity)gravity;
- (NSArray<NSView *> *)viewsInGravity:(NSStackViewGravity)gravity;
- (void)setCustomSpacing:(CGFloat)spacing afterView:(NSView *)view;
- (CGFloat)customSpacingAfterView:(NSView *)view;
- (void)setVisibilityPriority:(NSStackViewVisibilityPriority)priority forView:(NSView *)view;
- (NSStackViewVisibilityPriority)visibilityPriorityForView:(NSView *)view;
- (void)setHuggingPriority:(NSLayoutPriority)priority forOrientation:(NSUserInterfaceLayoutOrientation)orientation;
- (NSLayoutPriority)huggingPriorityForOrientation:(NSUserInterfaceLayoutOrientation)orientation;
- (void)setClippingResistancePriority:(NSLayoutPriority)priority forOrientation:(NSUserInterfaceLayoutOrientation)orientation;
- (NSLayoutPriority)clippingResistancePriorityForOrientation:(NSUserInterfaceLayoutOrientation)orientation;
@end
#endif
#endif
