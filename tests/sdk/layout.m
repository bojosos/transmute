#import <AppKit/NSGridView.h>
#import <AppKit/NSStackView.h>
#import <AppKit/NSBox.h>
#include <stdio.h>

static NSView *leaf(void) {
    return [[[NSView alloc] initWithFrame:NSMakeRect(0, 0, 1, 1)] autorelease];
}

static int check_stack(void) {
    NSView *a = leaf(), *b = leaf(), *c = leaf();
    NSStackView *stack = [NSStackView stackViewWithViews:@[a, c]];
    [stack insertArrangedSubview:b atIndex:1];
    if (stack.arrangedSubviews.count != 3 || stack.arrangedSubviews[1] != b || b.superview != stack) return 1;
    stack.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    stack.distribution = NSStackViewDistributionFillEqually;
    stack.alignment = NSLayoutAttributeHeight;
    stack.spacing = 4;
    stack.edgeInsets = NSEdgeInsetsMake(2, 3, 2, 3);
    stack.frame = NSMakeRect(0, 0, 104, 24);
    [stack layoutSubtreeIfNeeded];
    if (a.frame.origin.x != 3 || b.frame.origin.x != 37 || c.frame.origin.x != 71 ||
        b.frame.size.width != 30 || b.frame.size.height != 20) return 2;
    [stack setCustomSpacing:9 afterView:a];
    [stack setHuggingPriority:415 forOrientation:stack.orientation];
    if ([stack customSpacingAfterView:a] != 9 || [stack huggingPriorityForOrientation:stack.orientation] != 415) return 3;
    [stack removeArrangedSubview:b];
    if (stack.arrangedSubviews.count != 2 || b.superview != stack) return 4;
    [b removeFromSuperview];
    [stack addView:b inGravity:NSStackViewGravityTrailing];
    if ([stack viewsInGravity:NSStackViewGravityTrailing].firstObject != b || stack.views.lastObject != b) return 5;
    [stack removeView:b];
    if (b.superview || stack.views.count != 2) return 6;
    [a removeFromSuperview];
    if (stack.arrangedSubviews.count != 1 || stack.arrangedSubviews.firstObject != c) return 7;
    return 0;
}

static int check_grid(void) {
    NSView *a = leaf(), *b = leaf(), *c = leaf(), *nested = leaf();
    [a addSubview:nested];
    NSGridView *grid = [NSGridView gridViewWithViews:@[@[a, b], @[[NSGridCell emptyContentView], c]]];
    NSGridRow *top = [grid rowAtIndex:0], *bottom = [grid rowAtIndex:1];
    NSGridColumn *left = [grid columnAtIndex:0], *right = [grid columnAtIndex:1];
    NSGridCell *cell = [grid cellAtColumnIndex:0 rowIndex:0];
    if (grid.numberOfRows != 2 || grid.numberOfColumns != 2 || grid.subviews.count != 3 ||
        [bottom cellAtIndex:0].contentView || [grid cellForView:nested] != cell) return 8;
    if (cell.row != top || cell.column != left || [left cellAtIndex:0] != cell ||
        [top cellAtIndex:0] != cell || top.gridView != grid || right.gridView != grid) return 9;
    grid.xPlacement = NSGridCellPlacementFill;
    grid.yPlacement = NSGridCellPlacementFill;
    grid.columnSpacing = 5;
    grid.rowSpacing = 3;
    left.width = 20;
    right.width = 30;
    top.height = 10;
    bottom.height = 15;
    grid.frame = NSMakeRect(0, 0, 55, 28);
    [grid layoutSubtreeIfNeeded];
    if (a.frame.origin.y != 18 || a.frame.size.width != 20 || b.frame.origin.x != 25 ||
        c.frame.origin.y != 0 || c.frame.size.height != 15) return 10;
    [grid moveRowAtIndex:0 toIndex:1];
    [grid moveColumnAtIndex:0 toIndex:1];
    if ([grid indexOfRow:top] != 1 || [grid indexOfColumn:left] != 1 ||
        [grid cellAtColumnIndex:1 rowIndex:1] != cell || cell.contentView != a) return 11;
    NSView *replacement = leaf();
    cell.contentView = replacement;
    if (a.superview || [grid cellForView:nested] || replacement.superview != grid) return 12;

    NSGridRow *inserted = [[grid insertRowAtIndex:1 withViews:@[a]] retain];
    if (inserted.numberOfCells != 2 || [inserted cellAtIndex:0].contentView != a ||
        [inserted cellAtIndex:1].contentView || [grid indexOfRow:top] != 2) return 13;
    [grid removeRowAtIndex:1];
    if (a.superview || inserted.gridView || [grid indexOfRow:inserted] != NSNotFound) return 14;
    [inserted release];
    NSGridColumn *extra = [grid addColumnWithViews:@[a, leaf(), leaf()]];
    if (extra.numberOfCells != 3 || grid.numberOfRows != 3 || grid.numberOfColumns != 3) return 15;
    [grid removeColumnAtIndex:2];
    if (a.superview || grid.numberOfColumns != 2 || [grid cellForView:replacement] != cell) return 16;
    return 0;
}

static int check_box(void) {
    NSBox *box = [[NSBox alloc] initWithFrame:NSMakeRect(0, 0, 100, 40)];
    NSView *original = [box.contentView retain], *content = leaf();
    box.boxType = NSBoxCustom;
    box.borderType = NSLineBorder;
    box.titlePosition = NSNoTitle;
    box.title = @"Options";
    box.contentViewMargins = NSMakeSize(6, 4);
    box.contentView = content;
    if (!original || original.superview || content.superview != box || box.contentView != content) return 17;
    if (content.frame.origin.x != 6 || content.frame.origin.y != 4 ||
        content.frame.size.width != 88 || content.frame.size.height != 32) return 18;
    box.borderWidth = 2;
    box.cornerRadius = 3.5;
    box.fillColor = [NSColor blueColor];
    if (box.borderWidth != 2 || box.cornerRadius != 3.5 || box.fillColor.blueComponent != 1 ||
        ![box.title isEqualToString:@"Options"]) return 19;
    [original release];
    [box release];
    return 0;
}

static int check_hidden_tracks(void) {
    NSGridView *grid = [NSGridView gridViewWithNumberOfColumns:2 rows:2];
    NSView *last = leaf();
    [grid cellAtColumnIndex:1 rowIndex:1].contentView = last;
    grid.xPlacement = NSGridCellPlacementFill;
    grid.yPlacement = NSGridCellPlacementFill;
    grid.columnSpacing = 5;
    grid.rowSpacing = 3;
    [grid columnAtIndex:0].width = 20;
    [grid columnAtIndex:1].width = 30;
    [grid rowAtIndex:0].height = 10;
    [grid rowAtIndex:1].height = 15;
    grid.frame = NSMakeRect(0, 0, 55, 28);
    [grid columnAtIndex:0].hidden = YES;
    [grid rowAtIndex:0].hidden = YES;
    [grid layoutSubtreeIfNeeded];
    // A single visible track has no preceding inter-track spacing.
    if (last.frame.origin.x != 0 || NSMaxY(last.frame) != 28) return 20;
    [grid columnAtIndex:0].hidden = NO;
    [grid rowAtIndex:0].hidden = NO;
    [grid layoutSubtreeIfNeeded];
    if (last.frame.origin.x != 25 || NSMaxY(last.frame) != 15) return 21;
    return 0;
}

static int check_grid_lifetime(void) {
    NSGridRow *row;
    NSGridColumn *column;
    NSGridCell *cell;
    @autoreleasepool {
        NSGridView *grid = [NSGridView gridViewWithNumberOfColumns:2 rows:1];
        row = [[grid rowAtIndex:0] retain];
        column = [[grid columnAtIndex:0] retain];
        cell = [[row cellAtIndex:0] retain];
        NSGridCell *removed = [[row cellAtIndex:1] retain];
        [grid removeColumnAtIndex:1];
        if (removed.column || removed.row) return 22;
        [removed release];
    }
    if (row.gridView || column.gridView || cell.row || cell.column) return 23;
    if (row.numberOfCells || column.numberOfCells) return 24;
    [cell release];
    [row release];
    [column release];
    return 0;
}

static int check_merged_cells(void) {
    NSView *head = leaf(), *replacement = leaf();
    NSGridView *grid = [NSGridView gridViewWithViews:@[@[head, [NSGridCell emptyContentView]]]];
    [grid columnAtIndex:0].width = 15;
    [grid columnAtIndex:1].width = 25;
    [grid rowAtIndex:0].height = 10;
    grid.columnSpacing = 4;
    grid.xPlacement = NSGridCellPlacementFill;
    grid.frame = NSMakeRect(0, 0, 44, 10);
    [grid mergeCellsInHorizontalRange:NSMakeRange(0, 2) verticalRange:NSMakeRange(0, 1)];
    [grid layoutSubtreeIfNeeded];
    if (head.frame.size.width != 44) return 25;
    [grid removeColumnAtIndex:0];
    [grid cellAtColumnIndex:0 rowIndex:0].contentView = replacement;
    [grid layoutSubtreeIfNeeded];
    if (head.superview || replacement.frame.size.width != 25) return 26;
    return 0;
}

int main(void) {
    @autoreleasepool {
        int error = check_stack();
        if (!error) error = check_grid();
        if (!error) error = check_box();
        if (!error) error = check_hidden_tracks();
        if (!error) error = check_grid_lifetime();
        if (!error) error = check_merged_cells();
        if (error) return error;
    }
    puts("SDK AppKit layout passed");
    return 0;
}
