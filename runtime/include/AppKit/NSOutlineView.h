#ifndef ALCHEMY_NSOUTLINEVIEW_H
#define ALCHEMY_NSOUTLINEVIEW_H
#include "NSTableView.h"
#ifdef __OBJC__
@class NSOutlineView;
APPKIT_EXTERN NSNotificationName const NSOutlineViewSelectionDidChangeNotification;
APPKIT_EXTERN NSNotificationName const NSOutlineViewItemDidExpandNotification;
APPKIT_EXTERN NSNotificationName const NSOutlineViewItemDidCollapseNotification;

@protocol NSOutlineViewDataSource <NSTableViewDataSource>
@optional
- (NSInteger)outlineView:(NSOutlineView *)view numberOfChildrenOfItem:(id)item;
- (id)outlineView:(NSOutlineView *)view child:(NSInteger)index ofItem:(id)item;
- (BOOL)outlineView:(NSOutlineView *)view isItemExpandable:(id)item;
- (id)outlineView:(NSOutlineView *)view objectValueForTableColumn:(NSTableColumn *)column byItem:(id)item;
- (void)outlineView:(NSOutlineView *)view setObjectValue:(id)value forTableColumn:(NSTableColumn *)column byItem:(id)item;
@end
@protocol NSOutlineViewDelegate <NSTableViewDelegate>
@optional
- (NSView *)outlineView:(NSOutlineView *)view viewForTableColumn:(NSTableColumn *)column item:(id)item;
- (BOOL)outlineView:(NSOutlineView *)view shouldSelectItem:(id)item;
- (BOOL)outlineView:(NSOutlineView *)view shouldEditTableColumn:(NSTableColumn *)column item:(id)item;
- (void)outlineViewSelectionDidChange:(NSNotification *)notification;
@end
@interface NSOutlineView : NSTableView
@property (assign) id<NSOutlineViewDataSource> dataSource;
@property (assign) id<NSOutlineViewDelegate> delegate;
@property (strong) NSTableColumn *outlineTableColumn;
@property CGFloat indentationPerLevel;
- (NSInteger)numberOfChildrenOfItem:(id)item;
- (id)child:(NSInteger)index ofItem:(id)item;
- (NSInteger)childIndexForItem:(id)item;
- (id)itemAtRow:(NSInteger)row;
- (NSInteger)rowForItem:(id)item;
- (NSInteger)levelForRow:(NSInteger)row;
- (NSInteger)levelForItem:(id)item;
- (id)parentForItem:(id)item;
- (BOOL)isExpandable:(id)item;
- (BOOL)isItemExpanded:(id)item;
- (void)expandItem:(id)item;
- (void)expandItem:(id)item expandChildren:(BOOL)expand;
- (void)collapseItem:(id)item;
- (void)collapseItem:(id)item collapseChildren:(BOOL)collapse;
- (void)reloadItem:(id)item;
- (void)reloadItem:(id)item reloadChildren:(BOOL)reload;
@end
#endif
#endif
