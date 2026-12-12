/* No window or run loop. Exercise mixed object, scalar, selector and geometry calls. */
#import <AppKit/NSButton.h>
#import <AppKit/NSTableColumn.h>
#import <AppKit/NSTableView.h>
#import <AppKit/NSTextField.h>
#include <stdio.h>

@interface Inspector : NSObject <NSTableViewDataSource> {
    @public NSInteger clicks;
    NSTextField *label;
}
- (void)toggle:(NSButton *)button;
@end
@implementation Inspector
- (NSInteger)numberOfRowsInTableView:(NSTableView *)table {
    return table.tableColumns.count == 1 ? 3 : 0;
}
- (void)toggle:(NSButton *)button {
    clicks++;
    label.stringValue = button.state == NSControlStateValueOn ? [button title] : @"Disabled";
}
@end

int main(void) {
    @autoreleasepool {
        Inspector *target = [[Inspector alloc] init];
        target->label = [NSTextField labelWithString:@"Disabled"];
        NSButton *button = [NSButton checkboxWithTitle:@"Preview" target:target action:@selector(toggle:)];
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 320, 90)];
        button.frame = NSMakeRect(8.5, 10, 90, 22);
        [view addSubview:button];
        [view addSubview:target->label];
        if (button.superview != view || view.subviews.count != 2 || NSMaxX(button.frame) != 98.5) return 1;
        [button performClick:nil];
        if (target->clicks != 1 || ![target->label.stringValue isEqualToString:@"Preview"]) return 2;
        button.enabled = NO;
        [button performClick:nil];
        if (target->clicks != 1 || button.state != NSControlStateValueOn) return 3;

        NSSlider *slider = [NSSlider sliderWithValue:0.25 minValue:-1 maxValue:1 target:nil action:NULL];
        if (slider.doubleValue != 0.25 || slider.minValue != -1 || slider.maxValue != 1) return 4;
        slider.doubleValue = 2.5;
        if (slider.doubleValue != 1) return 5;

        NSMenu *menu = [[NSMenu alloc] initWithTitle:@"View"];
        NSMenuItem *item = [menu addItemWithTitle:button.title action:@selector(toggle:) keyEquivalent:@"p"];
        item.target = target;
        item.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagShift;
        if ([menu itemAtIndex:0] != item || item.target != target ||
            item.keyEquivalentModifierMask != 0x120000) return 6;

        button.translatesAutoresizingMaskIntoConstraints = NO;
        NSLayoutConstraint *width = [button.widthAnchor constraintEqualToConstant:90.5];
        width.priority = 725.5f;
        NSLayoutConstraint *leading = [button.leadingAnchor constraintEqualToAnchor:view.leadingAnchor constant:8.5];
        [NSLayoutConstraint activateConstraints:@[width, leading]];
        if (!width.active || width.priority != 725.5f || width.constant != 90.5 ||
            leading.firstItem != button || leading.secondItem != view || leading.constant != 8.5) return 7;
        [NSLayoutConstraint deactivateConstraints:@[width, leading]];
        if (leading.active || width.active) return 8;

        NSTableView *table = [[NSTableView alloc] initWithFrame:view.bounds];
        NSTableColumn *column = [[NSTableColumn alloc] initWithIdentifier:@"name"];
        column.title = @"Name";
        [table addTableColumn:column];
        table.dataSource = target;
        [table reloadData];
        if (table.numberOfRows != 3 || ![table.tableColumns[0].title isEqualToString:@"Name"]) return 9;
        [table selectRowIndexes:[NSIndexSet indexSetWithIndex:2] byExtendingSelection:NO];
        if (table.selectedRow != 2 || ![table.selectedRowIndexes containsIndex:2]) return 10;
        puts("SDK controls passed");
    }
    return 0;
}
