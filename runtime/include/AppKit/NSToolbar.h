#ifndef ALCHEMY_NSTOOLBAR_H
#define ALCHEMY_NSTOOLBAR_H
#include "AppKit.h"
#ifdef __OBJC__
@class NSToolbarItem;
typedef NSString *NSToolbarIdentifier;
typedef NSString *NSToolbarItemIdentifier;
typedef NS_ENUM(NSUInteger, NSToolbarDisplayMode) {
    NSToolbarDisplayModeDefault = 0, NSToolbarDisplayModeIconAndLabel = 1,
    NSToolbarDisplayModeIconOnly = 2, NSToolbarDisplayModeLabelOnly = 3
};
typedef NS_ENUM(NSUInteger, NSToolbarSizeMode) {
    NSToolbarSizeModeDefault = 0, NSToolbarSizeModeRegular = 1, NSToolbarSizeModeSmall = 2
};
@protocol NSToolbarDelegate <NSObject>
@optional
- (NSToolbarItem *)toolbar:(NSToolbar *)toolbar itemForItemIdentifier:(NSToolbarItemIdentifier)identifier
    willBeInsertedIntoToolbar:(BOOL)willInsert;
- (void)toolbarWillAddItem:(NSNotification *)notification;
- (void)toolbarDidRemoveItem:(NSNotification *)notification;
@end
@protocol NSToolbarItemValidation <NSObject>
- (BOOL)validateToolbarItem:(NSToolbarItem *)item;
@end
@interface NSToolbar : NSObject
- (instancetype)initWithIdentifier:(NSToolbarIdentifier)identifier;
@property (readonly) NSToolbarIdentifier identifier;
@property (assign) id<NSToolbarDelegate> delegate;
@property (readonly) NSArray<NSToolbarItem *> *items;
@property (readonly) NSArray<NSToolbarItem *> *visibleItems;
@property (getter=isVisible) BOOL visible;
@property NSToolbarDisplayMode displayMode;
@property NSToolbarSizeMode sizeMode;
@property BOOL allowsUserCustomization;
@property BOOL autosavesConfiguration;
@property BOOL showsBaselineSeparator;
@property (copy) NSToolbarItemIdentifier selectedItemIdentifier;
- (void)insertItemWithItemIdentifier:(NSToolbarItemIdentifier)identifier atIndex:(NSInteger)index;
- (void)removeItemAtIndex:(NSInteger)index;
- (void)validateVisibleItems;
@end
@interface NSToolbarItem : NSObject
- (instancetype)initWithItemIdentifier:(NSToolbarItemIdentifier)identifier;
@property (readonly) NSToolbarItemIdentifier itemIdentifier;
@property (readonly) NSToolbar *toolbar;
@property (copy) NSString *label;
@property (copy) NSString *paletteLabel;
@property (copy) NSString *toolTip;
@property (retain) NSImage *image;
@property (retain) NSView *view;
@property (retain) NSMenuItem *menuFormRepresentation;
@property (assign) id target;
@property SEL action;
@property NSInteger tag;
@property (getter=isEnabled) BOOL enabled;
@property BOOL autovalidates;
@property (getter=isBordered) BOOL bordered;
@property NSSize minSize;
@property NSSize maxSize;
- (void)validate;
@end
typedef NS_ENUM(NSInteger, NSToolbarItemGroupSelectionMode) {
    NSToolbarItemGroupSelectionModeSelectOne = 0, NSToolbarItemGroupSelectionModeSelectAny = 1,
    NSToolbarItemGroupSelectionModeMomentary = 2
};
@interface NSToolbarItemGroup : NSToolbarItem
+ (instancetype)groupWithItemIdentifier:(NSToolbarItemIdentifier)identifier titles:(NSArray<NSString *> *)titles
    selectionMode:(NSToolbarItemGroupSelectionMode)mode labels:(NSArray<NSString *> *)labels target:(id)target action:(SEL)action;
+ (instancetype)groupWithItemIdentifier:(NSToolbarItemIdentifier)identifier images:(NSArray<NSImage *> *)images
    selectionMode:(NSToolbarItemGroupSelectionMode)mode labels:(NSArray<NSString *> *)labels target:(id)target action:(SEL)action;
@property (copy) NSArray<NSToolbarItem *> *subitems;
@property NSToolbarItemGroupSelectionMode selectionMode;
@property NSInteger selectedIndex;
- (void)setSelected:(BOOL)selected atIndex:(NSInteger)index;
- (BOOL)isSelectedAtIndex:(NSInteger)index;
@end
#endif
#endif
