#import <AppKit/AppKit.h>
#include <stdio.h>

@interface Tile : NSCollectionViewItem
@end
@implementation Tile
- (void)loadView {
    self.view = [[[NSView alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)] autorelease];
}
@end

@interface Source : NSObject <NSCollectionViewDataSource, NSOutlineViewDataSource>
@end
@implementation Source
- (NSInteger)collectionView:(NSCollectionView *)view numberOfItemsInSection:(NSInteger)section {
    return section == 0 ? 3 : 0;
}
- (NSCollectionViewItem *)collectionView:(NSCollectionView *)view itemForRepresentedObjectAtIndexPath:(NSIndexPath *)path {
    NSCollectionViewItem *item = [view makeItemWithIdentifier:@"tile" forIndexPath:path];
    item.representedObject = path;
    return item;
}
- (NSInteger)outlineView:(NSOutlineView *)view numberOfChildrenOfItem:(id)item {
    return !item || [item isEqualToString:@"root"] ? 1 : 0;
}
- (id)outlineView:(NSOutlineView *)view child:(NSInteger)index ofItem:(id)item {
    return item ? @"leaf" : @"root";
}
- (BOOL)outlineView:(NSOutlineView *)view isItemExpandable:(id)item {
    return [item isEqualToString:@"root"];
}
@end

int main(void) {
    @autoreleasepool {
        Source *source = [[Source alloc] init];
        NSCollectionView *tiles = [[NSCollectionView alloc] initWithFrame:NSMakeRect(0, 0, 230, 160)];
        NSCollectionViewFlowLayout *flow = [[NSCollectionViewFlowLayout alloc] init];
        flow.itemSize = NSMakeSize(100, 40);
        flow.minimumInteritemSpacing = 10;
        flow.minimumLineSpacing = 8;
        flow.sectionInset = NSEdgeInsetsMake(5, 10, 5, 10);
        tiles.collectionViewLayout = flow;
        [tiles registerClass:[Tile class] forItemWithIdentifier:@"tile"];
        tiles.dataSource = source;
        tiles.selectable = YES;
        [tiles reloadData];
        if (flow.collectionView != tiles || tiles.numberOfSections != 1 || [tiles numberOfItemsInSection:0] != 3) return 1;
        NSIndexPath *last = [NSIndexPath indexPathForItem:2 inSection:0];
        NSCollectionViewItem *item = [tiles itemAtIndexPath:last];
        if (item.collectionView != tiles || ![item.representedObject isEqual:last] ||
            ![[tiles indexPathForItem:item] isEqual:last]) return 2;
        NSRect rect = [flow layoutAttributesForItemAtIndexPath:last].frame;
        if (rect.origin.x != 10 || rect.origin.y != 53 || rect.size.width != 100 ||
            ![[tiles indexPathForItemAtPoint:NSMakePoint(12, 55)] isEqual:last]) return 3;
        tiles.selectionIndexPaths = [NSSet setWithObject:last];
        if (!item.selected || ![tiles.selectionIndexes containsIndex:2]) return 4;

        NSCollectionViewGridLayout *grid = [[NSCollectionViewGridLayout alloc] init];
        grid.maximumNumberOfColumns = 2;
        grid.maximumNumberOfRows = 1;
        grid.minimumItemSize = NSMakeSize(90, 40);
        tiles.collectionViewLayout = grid;
        if (!item.view.hidden || [tiles itemAtIndex:1].view.hidden) return 5;

        NSOutlineView *outline = [[NSOutlineView alloc] initWithFrame:NSMakeRect(0, 0, 100, 160)];
        outline.dataSource = source;
        [outline reloadData];
        id root = [outline itemAtRow:0];
        if (![root isEqualToString:@"root"] || outline.numberOfRows != 1) return 6;
        [outline expandItem:root];
        id leaf = [outline itemAtRow:1];
        if (![leaf isEqualToString:@"leaf"] || [outline parentForItem:leaf] != root || [outline levelForItem:leaf] != 1) return 7;
        [outline collapseItem:root];
        if (outline.numberOfRows != 1 || [outline isItemExpanded:root]) return 8;

        NSSplitView *split = [[NSSplitView alloc] initWithFrame:NSMakeRect(0, 0, 331, 160)];
        split.vertical = YES;
        split.dividerStyle = NSSplitViewDividerStyleThin;
        [split addArrangedSubview:outline];
        [split addArrangedSubview:tiles];
        [split setPosition:100 ofDividerAtIndex:0];
        if (split.arrangedSubviews.count != 2 || NSWidth(outline.frame) != 100 ||
            NSMinX(tiles.frame) != 100 + split.dividerThickness || NSMaxX(tiles.frame) != 331) return 9;
        [split release];
        [outline release];
        [grid release];
        [flow release];
        [tiles release];
        [source release];
    }
    puts("SDK collections UI passed");
    return 0;
}
