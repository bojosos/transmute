/* Exercise table layout and view identity without a window or run loop. */
#import <AppKit/NSTableView.h>
#import <AppKit/NSTableRowView.h>
#import <AppKit/NSTextField.h>
#include <stdio.h>

@interface Rows : NSObject <NSTableViewDataSource, NSTableViewDelegate>
@end
@implementation Rows
- (NSInteger)numberOfRowsInTableView:(NSTableView *)table { return 3; }
- (CGFloat)tableView:(NSTableView *)table heightOfRow:(NSInteger)row {
    return row == 1 ? 24.5 : 16;
}
- (NSView *)tableView:(NSTableView *)table viewForTableColumn:(NSTableColumn *)column row:(NSInteger)row {
    if ([column.identifier isEqualToString:@"icon"]) return nil;
    return [NSTextField labelWithString:row == 1 ? @"middle" : @"edge"];
}
@end

int main(void) {
    @autoreleasepool {
        Rows *source = [[Rows alloc] init];
        NSTableView *table = [[NSTableView alloc] initWithFrame:NSMakeRect(0, 0, 200, 120)];
        NSTableColumn *icon = [[NSTableColumn alloc] initWithIdentifier:@"icon"];
        NSTableColumn *name = [[NSTableColumn alloc] initWithIdentifier:@"name"];
        icon.width = 32;
        name.width = 100;
        table.intercellSpacing = NSMakeSize(4, 2);
        [table addTableColumn:icon];
        [table addTableColumn:name];
        table.dataSource = source;
        table.delegate = source;
        [table reloadData];
        if (table.numberOfColumns != 2 || [table tableColumnWithIdentifier:@"name"] != name ||
            [table columnWithIdentifier:@"name"] != 1 || [table columnWithIdentifier:@"unknown"] != -1) return 1;

        NSRect row = [table rectOfRow:1];
        NSRect cell = [table frameOfCellAtColumn:1 row:1];
        if (NSMinY(row) != 18 || NSHeight(row) != 26.5 || NSMinY(cell) != 19 || NSHeight(cell) != 24.5 ||
            [table rowAtPoint:cell.origin] != 1 || [table columnAtPoint:cell.origin] != 1) return 2;
        NSRange crossing = [table rowsInRect:NSMakeRect(1, 17.875, 12, 0.25)];
        NSRange clipped = [table rowsInRect:NSMakeRect(1, -8, 12, 26)];
        if (crossing.location != 0 || crossing.length != 2 || clipped.location != 0 || clipped.length != 1 ||
            [table rowsInRect:NSMakeRect(1, 40, 12, 0)].length != 0 ||
            [table rowsInRect:NSMakeRect(1, 60, 12, 20)].length != 1) return 3;

        NSTableRowView *middle = [table rowViewAtRow:1 makeIfNecessary:YES];
        NSTextField *label = (NSTextField *)[table viewAtColumn:1 row:1 makeIfNecessary:YES];
        if (!middle || ![label.stringValue isEqualToString:@"middle"] || [middle viewAtColumn:0] ||
            [middle viewAtColumn:1] != label || [table rowForView:label] != 1 || [table columnForView:label] != 1) return 4;
        table.allowsMultipleSelection = YES;
        [table selectRowIndexes:[NSIndexSet indexSetWithIndex:1] byExtendingSelection:NO];
        [table selectRowIndexes:[NSIndexSet indexSetWithIndex:2] byExtendingSelection:YES];
        if (!middle.selected || ![table isRowSelected:2] || table.numberOfSelectedRows != 2) return 5;
        [table deselectRow:1];
        if (middle.selected || table.numberOfSelectedRows != 1) return 6;
        [table deselectAll:nil];
        if (table.selectedRow != -1) return 7;

        [label retain];
        icon.hidden = YES;
        if ([table columnAtPoint:NSMakePoint(10, 10)] != 1 ||
            [table rowForView:label] != -1) return 8;
        [label release];
        [table release];
        [icon release];
        [name release];
        [source release];
    }
    puts("SDK AppKit views passed");
    return 0;
}
