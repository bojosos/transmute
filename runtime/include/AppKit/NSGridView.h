#ifndef ALCHEMY_NSGRIDVIEW_H
#define ALCHEMY_NSGRIDVIEW_H
#include "AppKit.h"
#ifdef __OBJC__
typedef NSInteger NSGridCellPlacement;
enum {
    NSGridCellPlacementInherited = 0, NSGridCellPlacementNone = 1,
    NSGridCellPlacementLeading = 2, NSGridCellPlacementTop = 2,
    NSGridCellPlacementTrailing = 3, NSGridCellPlacementBottom = 3,
    NSGridCellPlacementCenter = 4, NSGridCellPlacementFill = 5
};
typedef NSInteger NSGridRowAlignment;
enum {
    NSGridRowAlignmentInherited = 0, NSGridRowAlignmentNone = 1,
    NSGridRowAlignmentFirstBaseline = 2, NSGridRowAlignmentLastBaseline = 3
};
#define NSGridViewSizeForContent ((CGFloat)__DBL_MAX__)

@class NSGridRow, NSGridColumn, NSGridCell;
@interface NSGridView : NSView
+ (instancetype)gridViewWithViews:(NSArray<NSArray<NSView *> *> *)views;
+ (instancetype)gridViewWithNumberOfColumns:(NSInteger)columns rows:(NSInteger)rows;
@property (readonly) NSInteger numberOfRows, numberOfColumns;
@property CGFloat rowSpacing, columnSpacing;
@property NSGridCellPlacement xPlacement, yPlacement;
@property NSGridRowAlignment rowAlignment;
- (NSGridRow *)rowAtIndex:(NSInteger)index;
- (NSGridColumn *)columnAtIndex:(NSInteger)index;
- (NSInteger)indexOfRow:(NSGridRow *)row;
- (NSInteger)indexOfColumn:(NSGridColumn *)column;
- (NSGridCell *)cellAtColumnIndex:(NSInteger)column rowIndex:(NSInteger)row;
- (NSGridCell *)cellForView:(NSView *)view;
- (NSGridRow *)addRowWithViews:(NSArray<NSView *> *)views;
- (NSGridColumn *)addColumnWithViews:(NSArray<NSView *> *)views;
- (NSGridRow *)insertRowAtIndex:(NSInteger)index withViews:(NSArray<NSView *> *)views;
- (NSGridColumn *)insertColumnAtIndex:(NSInteger)index withViews:(NSArray<NSView *> *)views;
- (void)moveRowAtIndex:(NSInteger)fromIndex toIndex:(NSInteger)toIndex;
- (void)moveColumnAtIndex:(NSInteger)fromIndex toIndex:(NSInteger)toIndex;
- (void)removeRowAtIndex:(NSInteger)index;
- (void)removeColumnAtIndex:(NSInteger)index;
- (void)mergeCellsInHorizontalRange:(NSRange)columns verticalRange:(NSRange)rows;
@end

@interface NSGridCell : NSObject
+ (NSView *)emptyContentView;
@property (strong) NSView *contentView;
@property (readonly) NSGridRow *row;
@property (readonly) NSGridColumn *column;
@property NSGridCellPlacement xPlacement, yPlacement;
@property NSGridRowAlignment rowAlignment;
@end

@interface NSGridRow : NSObject
@property (readonly) NSGridView *gridView;
@property (readonly) NSInteger numberOfCells;
- (NSGridCell *)cellAtIndex:(NSInteger)index;
@property CGFloat height, topPadding, bottomPadding;
@property NSGridCellPlacement yPlacement;
@property NSGridRowAlignment rowAlignment;
@property (getter=isHidden) BOOL hidden;
@end

@interface NSGridColumn : NSObject
@property (readonly) NSGridView *gridView;
@property (readonly) NSInteger numberOfCells;
- (NSGridCell *)cellAtIndex:(NSInteger)index;
@property CGFloat width, leadingPadding, trailingPadding;
@property NSGridCellPlacement xPlacement;
@property (getter=isHidden) BOOL hidden;
@end
#endif
#endif
