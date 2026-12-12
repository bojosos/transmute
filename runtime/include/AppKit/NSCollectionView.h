#ifndef ALCHEMY_NSCOLLECTIONVIEW_H
#define ALCHEMY_NSCOLLECTIONVIEW_H
#include "AppKit.h"
#ifdef __OBJC__
@class NSCollectionView, NSCollectionViewLayout, NSCollectionViewItem, NSImageView;

@interface NSIndexPath (NSCollectionViewAdditions)
+ (instancetype)indexPathForItem:(NSInteger)item inSection:(NSInteger)section;
@property (readonly) NSInteger item;
@property (readonly) NSInteger section;
@end

typedef NSString *NSCollectionViewSupplementaryElementKind;
APPKIT_EXTERN NSCollectionViewSupplementaryElementKind const NSCollectionElementKindSectionHeader;
APPKIT_EXTERN NSCollectionViewSupplementaryElementKind const NSCollectionElementKindSectionFooter;
typedef NSInteger NSCollectionElementCategory;
enum { NSCollectionElementCategoryItem = 0, NSCollectionElementCategorySupplementaryView = 1,
       NSCollectionElementCategoryDecorationView = 2 };
typedef NSInteger NSCollectionViewScrollDirection;
enum { NSCollectionViewScrollDirectionVertical = 0, NSCollectionViewScrollDirectionHorizontal = 1 };
typedef NSUInteger NSCollectionViewScrollPosition;
enum { NSCollectionViewScrollPositionNone = 0 };

@interface NSCollectionViewLayoutAttributes : NSObject <NSCopying>
+ (instancetype)layoutAttributesForItemWithIndexPath:(NSIndexPath *)indexPath;
+ (instancetype)layoutAttributesForSupplementaryViewOfKind:(NSCollectionViewSupplementaryElementKind)kind
                                            withIndexPath:(NSIndexPath *)indexPath;
@property NSRect frame;
@property NSSize size;
@property CGFloat alpha;
@property NSInteger zIndex;
@property (getter=isHidden) BOOL hidden;
@property (strong) NSIndexPath *indexPath;
@property (readonly) NSCollectionElementCategory representedElementCategory;
@property (readonly) NSString *representedElementKind;
@end

@interface NSCollectionViewLayout : NSObject
+ (Class)layoutAttributesClass;
@property (readonly) NSCollectionView *collectionView;
@property (readonly) NSSize collectionViewContentSize;
- (void)prepareLayout;
- (void)invalidateLayout;
- (BOOL)shouldInvalidateLayoutForBoundsChange:(NSRect)newBounds;
- (NSArray<NSCollectionViewLayoutAttributes *> *)layoutAttributesForElementsInRect:(NSRect)rect;
- (NSCollectionViewLayoutAttributes *)layoutAttributesForItemAtIndexPath:(NSIndexPath *)path;
- (NSCollectionViewLayoutAttributes *)layoutAttributesForSupplementaryViewOfKind:(NSCollectionViewSupplementaryElementKind)kind
                                                                     atIndexPath:(NSIndexPath *)path;
@end
@interface NSCollectionViewFlowLayout : NSCollectionViewLayout
@property NSSize itemSize;
@property NSSize estimatedItemSize;
@property CGFloat minimumLineSpacing;
@property CGFloat minimumInteritemSpacing;
@property NSEdgeInsets sectionInset;
@property NSSize headerReferenceSize;
@property NSSize footerReferenceSize;
@property NSCollectionViewScrollDirection scrollDirection;
@property BOOL sectionHeadersPinToVisibleBounds;
@property BOOL sectionFootersPinToVisibleBounds;
@end
@interface NSCollectionViewGridLayout : NSCollectionViewLayout
@property NSUInteger maximumNumberOfRows;
@property NSUInteger maximumNumberOfColumns;
@property NSSize minimumItemSize;
@property NSSize maximumItemSize;
@property CGFloat minimumInteritemSpacing;
@property CGFloat minimumLineSpacing;
@property NSEdgeInsets margins;
@property (copy) NSArray<NSColor *> *backgroundColors;
@end

@interface NSCollectionViewItem : NSViewController
@property (readonly) NSCollectionView *collectionView;
@property (getter=isSelected) BOOL selected;
@property (assign) NSImageView *imageView;
@property (assign) NSTextField *textField;
@end

@protocol NSCollectionViewDataSource <NSObject>
- (NSInteger)collectionView:(NSCollectionView *)view numberOfItemsInSection:(NSInteger)section;
- (NSCollectionViewItem *)collectionView:(NSCollectionView *)view itemForRepresentedObjectAtIndexPath:(NSIndexPath *)path;
@optional
- (NSInteger)numberOfSectionsInCollectionView:(NSCollectionView *)view;
- (NSView *)collectionView:(NSCollectionView *)view viewForSupplementaryElementOfKind:(NSCollectionViewSupplementaryElementKind)kind
               atIndexPath:(NSIndexPath *)path;
@end
@protocol NSCollectionViewDelegate <NSObject>
@optional
- (NSSet<NSIndexPath *> *)collectionView:(NSCollectionView *)view shouldSelectItemsAtIndexPaths:(NSSet<NSIndexPath *> *)paths;
- (NSSet<NSIndexPath *> *)collectionView:(NSCollectionView *)view shouldDeselectItemsAtIndexPaths:(NSSet<NSIndexPath *> *)paths;
- (void)collectionView:(NSCollectionView *)view didSelectItemsAtIndexPaths:(NSSet<NSIndexPath *> *)paths;
- (void)collectionView:(NSCollectionView *)view didDeselectItemsAtIndexPaths:(NSSet<NSIndexPath *> *)paths;
@end
@protocol NSCollectionViewDelegateFlowLayout <NSCollectionViewDelegate>
@optional
- (NSSize)collectionView:(NSCollectionView *)view layout:(NSCollectionViewLayout *)layout sizeForItemAtIndexPath:(NSIndexPath *)path;
- (NSEdgeInsets)collectionView:(NSCollectionView *)view layout:(NSCollectionViewLayout *)layout insetForSectionAtIndex:(NSInteger)section;
- (CGFloat)collectionView:(NSCollectionView *)view layout:(NSCollectionViewLayout *)layout minimumLineSpacingForSectionAtIndex:(NSInteger)section;
- (CGFloat)collectionView:(NSCollectionView *)view layout:(NSCollectionViewLayout *)layout minimumInteritemSpacingForSectionAtIndex:(NSInteger)section;
- (NSSize)collectionView:(NSCollectionView *)view layout:(NSCollectionViewLayout *)layout referenceSizeForHeaderInSection:(NSInteger)section;
- (NSSize)collectionView:(NSCollectionView *)view layout:(NSCollectionViewLayout *)layout referenceSizeForFooterInSection:(NSInteger)section;
@end

@interface NSCollectionView : NSView
@property (assign) id<NSCollectionViewDataSource> dataSource;
@property (assign) id<NSCollectionViewDelegate> delegate;
@property (strong) NSCollectionViewLayout *collectionViewLayout;
@property (copy) NSArray<NSColor *> *backgroundColors;
@property (getter=isSelectable) BOOL selectable;
@property BOOL allowsMultipleSelection;
@property BOOL allowsEmptySelection;
@property (copy) NSSet<NSIndexPath *> *selectionIndexPaths;
@property (copy) NSIndexSet *selectionIndexes;
@property (readonly) NSInteger numberOfSections;
- (NSInteger)numberOfItemsInSection:(NSInteger)section;
- (void)registerClass:(Class)itemClass forItemWithIdentifier:(NSUserInterfaceItemIdentifier)identifier;
- (NSCollectionViewItem *)makeItemWithIdentifier:(NSUserInterfaceItemIdentifier)identifier forIndexPath:(NSIndexPath *)path;
- (void)registerClass:(Class)viewClass forSupplementaryViewOfKind:(NSCollectionViewSupplementaryElementKind)kind
       withIdentifier:(NSUserInterfaceItemIdentifier)identifier;
- (NSView *)makeSupplementaryViewOfKind:(NSCollectionViewSupplementaryElementKind)kind
                         withIdentifier:(NSUserInterfaceItemIdentifier)identifier forIndexPath:(NSIndexPath *)path;
- (void)reloadData;
- (void)reloadSections:(NSIndexSet *)sections;
- (void)insertSections:(NSIndexSet *)sections;
- (void)deleteSections:(NSIndexSet *)sections;
- (void)reloadItemsAtIndexPaths:(NSSet<NSIndexPath *> *)paths;
- (void)insertItemsAtIndexPaths:(NSSet<NSIndexPath *> *)paths;
- (void)deleteItemsAtIndexPaths:(NSSet<NSIndexPath *> *)paths;
#ifdef __BLOCKS__
- (void)performBatchUpdates:(void (^)(void))updates completionHandler:(void (^)(BOOL finished))completionHandler;
#endif
- (NSCollectionViewItem *)itemAtIndexPath:(NSIndexPath *)path;
- (NSCollectionViewItem *)itemAtIndex:(NSUInteger)index;
- (NSIndexPath *)indexPathForItem:(NSCollectionViewItem *)item;
- (NSIndexPath *)indexPathForItemAtPoint:(NSPoint)point;
- (NSArray<NSCollectionViewItem *> *)visibleItems;
- (NSSet<NSIndexPath *> *)indexPathsForVisibleItems;
- (NSRect)frameForItemAtIndex:(NSUInteger)index;
- (void)selectItemsAtIndexPaths:(NSSet<NSIndexPath *> *)paths scrollPosition:(NSCollectionViewScrollPosition)position;
- (void)deselectItemsAtIndexPaths:(NSSet<NSIndexPath *> *)paths;
- (void)scrollToItemsAtIndexPaths:(NSSet<NSIndexPath *> *)paths scrollPosition:(NSCollectionViewScrollPosition)position;
- (void)selectAll:(id)sender;
- (void)deselectAll:(id)sender;
@end
#endif
#endif
