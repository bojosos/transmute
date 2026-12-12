#ifndef ALCHEMY_NSLAYOUTCONSTRAINT_H
#define ALCHEMY_NSLAYOUTCONSTRAINT_H
#include "AppKit.h"
#ifdef __OBJC__
typedef float NSLayoutPriority;
#define NSLayoutPriorityRequired 1000.0f
#define NSLayoutPriorityDefaultHigh 750.0f
#define NSLayoutPriorityDefaultLow 250.0f
typedef NSInteger NSLayoutAttribute;
enum {
    NSLayoutAttributeNotAnAttribute = 0, NSLayoutAttributeLeft = 1, NSLayoutAttributeRight = 2,
    NSLayoutAttributeTop = 3, NSLayoutAttributeBottom = 4, NSLayoutAttributeLeading = 5,
    NSLayoutAttributeTrailing = 6, NSLayoutAttributeWidth = 7, NSLayoutAttributeHeight = 8,
    NSLayoutAttributeCenterX = 9, NSLayoutAttributeCenterY = 10, NSLayoutAttributeLastBaseline = 11,
    NSLayoutAttributeFirstBaseline = 12
};
typedef NSInteger NSLayoutRelation;
enum { NSLayoutRelationLessThanOrEqual = -1, NSLayoutRelationEqual = 0, NSLayoutRelationGreaterThanOrEqual = 1 };
typedef NSInteger NSUserInterfaceLayoutOrientation;
enum { NSUserInterfaceLayoutOrientationHorizontal = 0, NSUserInterfaceLayoutOrientationVertical = 1 };

@interface NSLayoutConstraint : NSObject
+ (instancetype)constraintWithItem:(id)item attribute:(NSLayoutAttribute)attribute relatedBy:(NSLayoutRelation)relation
                            toItem:(id)other attribute:(NSLayoutAttribute)otherAttribute
                        multiplier:(CGFloat)multiplier constant:(CGFloat)constant;
+ (void)activateConstraints:(NSArray<NSLayoutConstraint *> *)constraints;
+ (void)deactivateConstraints:(NSArray<NSLayoutConstraint *> *)constraints;
@property (getter=isActive) BOOL active;
@property CGFloat constant;
@property NSLayoutPriority priority;
- (CGFloat)multiplier;
- (id)firstItem;
- (id)secondItem;
- (NSLayoutAttribute)firstAttribute;
- (NSLayoutAttribute)secondAttribute;
- (NSLayoutRelation)relation;
@end
@interface NSLayoutAnchor<AnchorType> : NSObject
- (NSLayoutConstraint *)constraintEqualToAnchor:(AnchorType)anchor;
- (NSLayoutConstraint *)constraintEqualToAnchor:(AnchorType)anchor constant:(CGFloat)constant;
- (NSLayoutConstraint *)constraintGreaterThanOrEqualToAnchor:(AnchorType)anchor;
- (NSLayoutConstraint *)constraintGreaterThanOrEqualToAnchor:(AnchorType)anchor constant:(CGFloat)constant;
- (NSLayoutConstraint *)constraintLessThanOrEqualToAnchor:(AnchorType)anchor;
- (NSLayoutConstraint *)constraintLessThanOrEqualToAnchor:(AnchorType)anchor constant:(CGFloat)constant;
@end
@class NSLayoutXAxisAnchor, NSLayoutYAxisAnchor, NSLayoutDimension;
@interface NSLayoutXAxisAnchor : NSLayoutAnchor<NSLayoutXAxisAnchor *>
@end
@interface NSLayoutYAxisAnchor : NSLayoutAnchor<NSLayoutYAxisAnchor *>
@end
@interface NSLayoutDimension : NSLayoutAnchor<NSLayoutDimension *>
- (NSLayoutConstraint *)constraintEqualToConstant:(CGFloat)constant;
- (NSLayoutConstraint *)constraintGreaterThanOrEqualToConstant:(CGFloat)constant;
- (NSLayoutConstraint *)constraintLessThanOrEqualToConstant:(CGFloat)constant;
- (NSLayoutConstraint *)constraintEqualToAnchor:(NSLayoutDimension *)anchor multiplier:(CGFloat)multiplier;
- (NSLayoutConstraint *)constraintEqualToAnchor:(NSLayoutDimension *)anchor multiplier:(CGFloat)multiplier constant:(CGFloat)constant;
@end
@interface NSView (NSConstraintBasedLayout)
@property BOOL translatesAutoresizingMaskIntoConstraints;
@property BOOL needsLayout;
- (void)layout;
- (void)layoutSubtreeIfNeeded;
- (NSSize)intrinsicContentSize;
- (NSSize)fittingSize;
- (void)invalidateIntrinsicContentSize;
- (NSArray<NSLayoutConstraint *> *)constraints;
- (void)addConstraint:(NSLayoutConstraint *)constraint;
- (void)removeConstraint:(NSLayoutConstraint *)constraint;
- (NSLayoutXAxisAnchor *)leftAnchor;
- (NSLayoutXAxisAnchor *)rightAnchor;
- (NSLayoutXAxisAnchor *)leadingAnchor;
- (NSLayoutXAxisAnchor *)trailingAnchor;
- (NSLayoutXAxisAnchor *)centerXAnchor;
- (NSLayoutYAxisAnchor *)topAnchor;
- (NSLayoutYAxisAnchor *)bottomAnchor;
- (NSLayoutYAxisAnchor *)centerYAnchor;
- (NSLayoutDimension *)widthAnchor;
- (NSLayoutDimension *)heightAnchor;
@end
@interface NSStackView : NSView
+ (instancetype)stackViewWithViews:(NSArray<NSView *> *)views;
@property NSUserInterfaceLayoutOrientation orientation;
@property NSLayoutAttribute alignment;
@property CGFloat spacing;
@property NSEdgeInsets edgeInsets;
- (NSArray<NSView *> *)arrangedSubviews;
- (void)addArrangedSubview:(NSView *)view;
- (void)insertArrangedSubview:(NSView *)view atIndex:(NSUInteger)index;
- (void)removeArrangedSubview:(NSView *)view;
@end
#endif
#endif
