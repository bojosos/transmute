#import <Foundation/Foundation.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        NSCalendar *calendar = [NSCalendar calendarWithIdentifier:NSCalendarIdentifierGregorian];
        NSTimeZone *gmt = [NSTimeZone timeZoneForSecondsFromGMT:0];
        NSTimeZone *east = [NSTimeZone timeZoneForSecondsFromGMT:19800];
        calendar.timeZone = gmt;
        if (!calendar || !gmt || east.secondsFromGMT != 19800 ||
            [NSCalendar calendarWithIdentifier:@"unknown-calendar"]) return 1;
        NSDateComponents *fields = [[NSDateComponents alloc] init];
        fields.calendar = calendar;
        fields.month = 2;
        fields.day = 29;
        fields.year = 1900;
        if (fields.validDate || fields.hour != NSDateComponentUndefined) return 2;
        fields.year = 2000;
        fields.hour = 21;
        if (!fields.validDate) return 3;
        NSDate *leap = fields.date;
        NSRange february = [calendar rangeOfUnit:NSCalendarUnitDay inUnit:NSCalendarUnitMonth forDate:leap];
        if (february.location != 1 || february.length != 29 ||
            [calendar ordinalityOfUnit:NSCalendarUnitDay inUnit:NSCalendarUnitYear forDate:leap] != 60) return 4;
        NSDateComponents *local = [calendar componentsInTimeZone:east fromDate:leap];
        if (local.month != 3 || local.day != 1 || local.hour != 2 || local.minute != 30) return 5;
        NSDate *next = [calendar dateByAddingUnit:NSCalendarUnitDay value:1 toDate:leap options:0];
        NSDateInterval *day = [[NSDateInterval alloc] initWithStartDate:leap endDate:next];
        if (day.duration != 86400 || ![day containsDate:[calendar startOfDayForDate:next]]) return 6;
        [day release];
        [fields release];

        NSISO8601DateFormatter *iso = [[NSISO8601DateFormatter alloc] init];
        iso.formatOptions = NSISO8601DateFormatWithInternetDateTime;
        iso.timeZone = gmt;
        if (![[iso stringFromDate:leap] isEqualToString:@"2000-02-29T21:00:00Z"] ||
            ![[iso dateFromString:@"2000-03-01T02:30:00+05:30"] isEqualToDate:leap]) return 7;
        [iso release];
        NSDateFormatter *formatter = [[NSDateFormatter alloc] init];
        formatter.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
        formatter.timeZone = east;
        formatter.dateFormat = @"yyyy-MM-dd HH:mm";
        NSString *text = [formatter stringFromDate:leap];
        if (![text isEqualToString:@"2000-03-01 02:30"] ||
            ![[formatter dateFromString:text] isEqualToDate:leap] || [formatter dateFromString:@"garbage"]) return 8;
        calendar.firstWeekday = 2;
        formatter.calendar = calendar;
        NSDateFormatter *snapshot = [formatter copy];
        calendar.firstWeekday = 1;
        [formatter release];
        BOOL calendarCopied = snapshot.calendar.firstWeekday == 2;
        snapshot.lenient = NO;
        BOOL badDay = [snapshot dateFromString:@"1900-02-29 12:00"] != nil;
        BOOL badHour = [snapshot dateFromString:@"2000-02-29 24:00"] != nil;
        // The same local hour in winter and summer uses different offsets.
        snapshot.timeZone = [NSTimeZone timeZoneWithName:@"Europe/Sofia"];
        NSDate *winter = [snapshot dateFromString:@"2024-01-15 12:00"];
        NSDate *summer = [snapshot dateFromString:@"2024-07-15 12:00"];
        BOOL seasonal = snapshot.timeZone && [[snapshot stringFromDate:winter] isEqualToString:@"2024-01-15 12:00"] &&
            [[snapshot stringFromDate:summer] isEqualToString:@"2024-07-15 12:00"] &&
            [summer timeIntervalSinceDate:winter] == 182 * 86400 - 3600;
        if (!calendarCopied || badDay || badHour || !seasonal) {
            printf("Calendar copied %d, accepted invalid day %d, invalid hour %d, seasonal offsets %d\n",
                   calendarCopied, badDay, badHour, seasonal);
            return 9;
        }
        snapshot.timeZone = east;
        if (![snapshot dateFromString:@"2000-02-29 12:00"]) return 10;
        snapshot.lenient = YES;
        NSDate *rolled = [snapshot dateFromString:@"1900-02-29 12:00"];
        if (![[snapshot stringFromDate:rolled] isEqualToString:@"1900-03-01 12:00"]) return 11;
        [snapshot release];
    }
    puts("SDK calendar passed");
    return 0;
}
