#ifndef ALCHEMY_NSSPLITVIEWCONTROLLER_H
#define ALCHEMY_NSSPLITVIEWCONTROLLER_H
#include "AppKit.h"
#ifdef __OBJC__
@class NSSplitView;
typedef NS_ENUM(NSInteger, NSSplitViewItemBehavior) {
    NSSplitViewItemBehaviorDefault = 0, NSSplitViewItemBehaviorSidebar = 1,
    NSSplitViewItemBehaviorContentList = 2, NSSplitViewItemBehaviorInspector = 3
};
@interface NSSplitViewItem : NSObject
+ (instancetype)splitViewItemWithViewController:(NSViewController *)controller;
+ (instancetype)sidebarWithViewController:(NSViewController *)controller;
+ (instancetype)contentListWithViewController:(NSViewController *)controller;
+ (instancetype)inspectorWithViewController:(NSViewController *)controller;
@property (retain) NSViewController *viewController;
@property (readonly) NSSplitViewItemBehavior behavior;
@property (getter=isCollapsed) BOOL collapsed;
@property BOOL canCollapse;
@property BOOL canCollapseFromWindowResize;
@property CGFloat minimumThickness;
@property CGFloat maximumThickness;
@property CGFloat automaticMaximumThickness;
@property CGFloat preferredThicknessFraction;
@end
@interface NSSplitViewController : NSViewController
@property (retain) NSSplitView *splitView;
@property (copy) NSArray<NSSplitViewItem *> *splitViewItems;
@property CGFloat minimumThicknessForInlineSidebars;
- (void)addSplitViewItem:(NSSplitViewItem *)item;
- (void)insertSplitViewItem:(NSSplitViewItem *)item atIndex:(NSInteger)index;
- (void)removeSplitViewItem:(NSSplitViewItem *)item;
- (NSSplitViewItem *)splitViewItemForViewController:(NSViewController *)controller;
@end
#endif
#endif
