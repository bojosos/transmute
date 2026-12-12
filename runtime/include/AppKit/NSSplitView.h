#ifndef ALCHEMY_NSSPLITVIEW_H
#define ALCHEMY_NSSPLITVIEW_H
#include "AppKit.h"
#ifdef __OBJC__
@class NSSplitView;
typedef NSInteger NSSplitViewDividerStyle;
enum { NSSplitViewDividerStyleThick = 1, NSSplitViewDividerStyleThin = 2,
       NSSplitViewDividerStylePaneSplitter = 3 };
@protocol NSSplitViewDelegate <NSObject>
@optional
- (void)splitViewDidResizeSubviews:(NSNotification *)notification;
- (void)splitView:(NSSplitView *)splitView resizeSubviewsWithOldSize:(NSSize)oldSize;
- (CGFloat)splitView:(NSSplitView *)splitView constrainMinCoordinate:(CGFloat)minimum ofSubviewAt:(NSInteger)index;
- (CGFloat)splitView:(NSSplitView *)splitView constrainMaxCoordinate:(CGFloat)maximum ofSubviewAt:(NSInteger)index;
- (CGFloat)splitView:(NSSplitView *)splitView constrainSplitPosition:(CGFloat)position ofSubviewAt:(NSInteger)index;
@end
@interface NSSplitView : NSView
@property (assign) id<NSSplitViewDelegate> delegate;
@property (getter=isVertical) BOOL vertical;
@property NSSplitViewDividerStyle dividerStyle;
@property (readonly) CGFloat dividerThickness;
@property (readonly) NSColor *dividerColor;
@property (readonly) NSArray<NSView *> *arrangedSubviews;
@property (getter=isSpringLoaded) BOOL springLoaded;
- (void)addArrangedSubview:(NSView *)view;
- (void)insertArrangedSubview:(NSView *)view atIndex:(NSInteger)index;
- (void)removeArrangedSubview:(NSView *)view;
- (BOOL)isSubviewCollapsed:(NSView *)view;
- (void)adjustSubviews;
- (void)setPosition:(CGFloat)position ofDividerAtIndex:(NSInteger)index;
- (CGFloat)minPossiblePositionOfDividerAtIndex:(NSInteger)index;
- (CGFloat)maxPossiblePositionOfDividerAtIndex:(NSInteger)index;
@end
#endif
#endif
