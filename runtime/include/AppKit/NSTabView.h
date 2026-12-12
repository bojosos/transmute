#ifndef ALCHEMY_NSTABVIEW_H
#define ALCHEMY_NSTABVIEW_H
#include "AppKit.h"
#ifdef __OBJC__
@class NSTabView, NSTabViewItem;
@protocol NSTabViewDelegate <NSObject>
@optional
- (BOOL)tabView:(NSTabView *)tabView shouldSelectTabViewItem:(NSTabViewItem *)item;
- (void)tabView:(NSTabView *)tabView willSelectTabViewItem:(NSTabViewItem *)item;
- (void)tabView:(NSTabView *)tabView didSelectTabViewItem:(NSTabViewItem *)item;
- (void)tabViewDidChangeNumberOfTabViewItems:(NSTabView *)tabView;
@end
@interface NSTabViewItem : NSObject
+ (instancetype)tabViewItemWithViewController:(NSViewController *)controller;
- (instancetype)initWithIdentifier:(id)identifier;
@property (retain) id identifier;
@property (copy) NSString *label;
@property (retain) NSView *view;
@property (readonly) NSViewController *viewController;
@property (readonly) NSTabView *tabView;
@end
@interface NSTabView : NSView
@property (assign) id<NSTabViewDelegate> delegate;
@property (copy) NSArray<NSTabViewItem *> *tabViewItems;
@property (readonly) NSInteger numberOfTabViewItems;
@property (readonly) NSTabViewItem *selectedTabViewItem;
@property (readonly) NSRect contentRect;
@property (readonly) NSSize minimumSize;
@property (retain) NSFont *font;
@property BOOL drawsBackground;
- (void)addTabViewItem:(NSTabViewItem *)item;
- (void)insertTabViewItem:(NSTabViewItem *)item atIndex:(NSInteger)index;
- (void)removeTabViewItem:(NSTabViewItem *)item;
- (NSTabViewItem *)tabViewItemAtIndex:(NSInteger)index;
- (NSTabViewItem *)tabViewItemAtPoint:(NSPoint)point;
- (NSInteger)indexOfTabViewItem:(NSTabViewItem *)item;
- (NSInteger)indexOfTabViewItemWithIdentifier:(id)identifier;
- (void)selectTabViewItem:(NSTabViewItem *)item;
- (void)selectTabViewItemAtIndex:(NSInteger)index;
- (void)selectTabViewItemWithIdentifier:(id)identifier;
- (void)selectFirstTabViewItem:(id)sender;
- (void)selectNextTabViewItem:(id)sender;
- (void)selectPreviousTabViewItem:(id)sender;
@end
@interface NSTabViewController : NSViewController <NSTabViewDelegate>
@property (readonly) NSTabView *tabView;
@property (copy) NSArray<NSTabViewItem *> *tabViewItems;
@property NSInteger selectedTabViewItemIndex;
- (void)addTabViewItem:(NSTabViewItem *)item;
- (void)removeTabViewItem:(NSTabViewItem *)item;
@end
#endif
#endif
