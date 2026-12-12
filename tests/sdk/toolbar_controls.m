#import <AppKit/AppKit.h>
#include <stdio.h>

@interface Commands : NSObject <NSToolbarDelegate, NSToolbarItemValidation>
@end
@implementation Commands
- (void)save:(id)sender {}
- (NSToolbarItem *)toolbar:(NSToolbar *)toolbar itemForItemIdentifier:(NSToolbarItemIdentifier)identifier
    willBeInsertedIntoToolbar:(BOOL)willInsert {
    NSToolbarItem *item = [[[NSToolbarItem alloc] initWithItemIdentifier:identifier] autorelease];
    item.label = @"Save";
    item.target = self;
    item.action = @selector(save:);
    item.autovalidates = YES;
    return item;
}
- (BOOL)validateToolbarItem:(NSToolbarItem *)item {
    return item.tag == 1;
}
@end

int main(void) {
    @autoreleasepool {
        Commands *commands = [[Commands alloc] init];
        NSToolbar *bar = [[NSToolbar alloc] initWithIdentifier:@"document"];
        bar.delegate = commands;
        [bar insertItemWithItemIdentifier:@"save" atIndex:0];
        NSToolbarItem *save = [bar.items.firstObject retain];
        if (save.toolbar != bar || ![save.itemIdentifier isEqualToString:@"save"]) return 1;
        [bar validateVisibleItems];
        if (save.isEnabled) return 2;
        save.tag = 1;
        [bar validateVisibleItems];
        if (!save.isEnabled) return 3;
        [bar removeItemAtIndex:0];
        if (save.toolbar || bar.items.count) return 4;
        [save release];
        [bar release];
        [commands release];

        NSToolbarItemGroup *group = [NSToolbarItemGroup groupWithItemIdentifier:@"mode" titles:@[@"Edit", @"Preview"]
            selectionMode:NSToolbarItemGroupSelectionModeSelectOne labels:nil target:nil action:NULL];
        group.selectedIndex = 0;
        [group setSelected:YES atIndex:1];
        if (group.subitems.count != 2 || group.selectedIndex != 1 || [group isSelectedAtIndex:0]) return 5;
        group.selectionMode = NSToolbarItemGroupSelectionModeSelectAny;
        [group setSelected:YES atIndex:0];
        if (![group isSelectedAtIndex:0] || ![group isSelectedAtIndex:1]) return 6;

        NSLevelIndicator *level = [[NSLevelIndicator alloc] initWithFrame:NSMakeRect(0, 0, 120, 24)];
        level.levelIndicatorStyle = NSLevelIndicatorStyleContinuousCapacity;
        level.minValue = -10;
        level.maxValue = 30;
        level.numberOfTickMarks = 5;
        level.doubleValue = 15;
        if ([level tickMarkValueAtIndex:1] != 0 || [level tickMarkValueAtIndex:4] != 30 || level.doubleValue != 15) return 7;
        if (![[level cell] isKindOfClass:[NSLevelIndicatorCell class]]) return 8;
        [level release];

        NSDatePicker *picker = [[NSDatePicker alloc] initWithFrame:NSMakeRect(0, 0, 200, 24)];
        picker.datePickerStyle = NSDatePickerStyleTextField;
        picker.datePickerElements = NSDatePickerElementFlagYearMonthDay | NSDatePickerElementFlagHourMinute;
        picker.timeZone = [NSTimeZone timeZoneForSecondsFromGMT:0];
        picker.dateValue = [NSDate dateWithTimeIntervalSince1970:1709164800];
        NSDatePickerCell *cell = (NSDatePickerCell *)picker.cell;
        if (![cell isKindOfClass:[NSDatePickerCell class]] || cell.datePickerElements != picker.datePickerElements) return 9;
        NSDate *value = picker.objectValue;
        NSDate *expected = [NSDate dateWithTimeIntervalSince1970:1709164800];
        if (cell.dateValue.timeIntervalSince1970 != 1709164800 || ![value isKindOfClass:[NSDate class]]) return 10;
        if (![value isEqual:expected] || ![expected isEqual:cell.dateValue]) return 11;
        if (value.hash != expected.hash) return 12;
        if ([value isEqual:[expected dateByAddingTimeInterval:1]] || [value isEqual:@"2024-02-29"] || [value isEqual:nil]) return 13;
        [picker release];
    }
    puts("SDK toolbar controls passed");
    return 0;
}
