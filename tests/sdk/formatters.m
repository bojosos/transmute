#import <Foundation/Foundation.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        NSNumberFormatter *decimal = [[NSNumberFormatter alloc] init];
        decimal.locale = [NSLocale localeWithLocaleIdentifier:@"en_US"];
        decimal.numberStyle = NSNumberFormatterDecimalStyle;
        decimal.minimumFractionDigits = 2;
        decimal.maximumFractionDigits = 2;
        decimal.usesGroupingSeparator = YES;
        NSString *price = [decimal stringFromNumber:@1234.5];
        if (![price isEqualToString:@"1,234.50"] || [decimal numberFromString:price].doubleValue != 1234.5) return 1;
        if ([decimal numberFromString:@"not a number"]) return 2;
        NSNumberFormatter *copy = [decimal copy];
        copy.decimalSeparator = @"~";
        if (![[copy stringFromNumber:@2] isEqualToString:@"2~00"] ||
            ![[decimal stringFromNumber:@2] isEqualToString:@"2.00"]) return 3;
        [copy release];

        NSListFormatter *list = [[NSListFormatter alloc] init];
        list.itemFormatter = decimal;
        if (![[list stringFromItems:@[@1, @2]] isEqualToString:@"1.00 and 2.00"]) return 4;
        [list release];
        [decimal release];

        NSByteCountFormatter *size = [[NSByteCountFormatter alloc] init];
        size.allowedUnits = NSByteCountFormatterUseKB;
        size.countStyle = NSByteCountFormatterCountStyleBinary;
        if (![[size stringFromByteCount:1024000] isEqualToString:@"1,000 KB"]) return 5;
        size.countStyle = NSByteCountFormatterCountStyleDecimal;
        if (![[size stringFromByteCount:1024000] isEqualToString:@"1,024 KB"]) return 6;
        [size release];

        NSDateComponentsFormatter *duration = [[NSDateComponentsFormatter alloc] init];
        duration.allowedUnits = NSCalendarUnitHour | NSCalendarUnitMinute | NSCalendarUnitSecond;
        duration.unitsStyle = NSDateComponentsFormatterUnitsStylePositional;
        if (![[duration stringFromTimeInterval:3661] isEqualToString:@"1:01:01"]) return 7;
        duration.unitsStyle = NSDateComponentsFormatterUnitsStyleFull;
        if (![[duration stringFromTimeInterval:3602] isEqualToString:@"1 hour, 2 seconds"]) return 8;
        [duration release];

        NSRelativeDateTimeFormatter *relative = [[NSRelativeDateTimeFormatter alloc] init];
        relative.dateTimeStyle = NSRelativeDateTimeFormatterStyleNamed;
        if (![[relative localizedStringFromTimeInterval:-86400] isEqualToString:@"yesterday"]) return 9;
        [relative release];

        NSDateInterval *interval = [[NSDateInterval alloc] initWithStartDate:[NSDate dateWithTimeIntervalSince1970:0]
                                                                  duration:3600];
        NSDateIntervalFormatter *range = [[NSDateIntervalFormatter alloc] init];
        range.timeZone = [NSTimeZone timeZoneForSecondsFromGMT:0];
        range.locale = [NSLocale localeWithLocaleIdentifier:@"en_US"];
        range.dateStyle = NSDateIntervalFormatterShortStyle;
        range.timeStyle = NSDateIntervalFormatterShortStyle;
        NSString *text = [range stringFromDateInterval:interval];
        if (![text containsString:@"12:00 AM"] || ![text containsString:@"1:00 AM"] ||
            ![text isEqualToString:[range stringFromDate:interval.startDate toDate:interval.endDate]]) return 10;
        [range release];
        [interval release];
    }
    puts("SDK formatters passed");
    return 0;
}
