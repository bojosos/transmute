#ifndef ALCHEMY_NSDATEFORMATTER_H
#define ALCHEMY_NSDATEFORMATTER_H
#include "Foundation.h"
#ifdef __OBJC__
@class NSCalendar, NSTimeZone;
@interface NSFormatter : NSObject <NSCopying>
- (NSString *)stringForObjectValue:(id)object;
- (BOOL)getObjectValue:(id *)object forString:(NSString *)string errorDescription:(NSString **)error;
@end
typedef NSUInteger NSDateFormatterStyle;
enum { NSDateFormatterNoStyle = 0, NSDateFormatterShortStyle = 1, NSDateFormatterMediumStyle = 2,
       NSDateFormatterLongStyle = 3, NSDateFormatterFullStyle = 4 };
typedef NSUInteger NSDateFormatterBehavior;
enum { NSDateFormatterBehaviorDefault = 0, NSDateFormatterBehavior10_4 = 1040 };
@interface NSDateFormatter : NSFormatter
@property NSDateFormatterStyle dateStyle, timeStyle;
@property NSDateFormatterBehavior formatterBehavior;
@property (copy) NSString *dateFormat;
@property (copy) NSLocale *locale;
@property (copy) NSCalendar *calendar;
@property (copy) NSTimeZone *timeZone;
@property (copy) NSDate *defaultDate;
@property (getter=isLenient) BOOL lenient;
@property BOOL doesRelativeDateFormatting;
@property (readonly) NSArray<NSString *> *monthSymbols, *shortMonthSymbols, *veryShortMonthSymbols;
@property (readonly) NSArray<NSString *> *weekdaySymbols, *shortWeekdaySymbols, *veryShortWeekdaySymbols;
@property (readonly) NSArray<NSString *> *eraSymbols, *longEraSymbols;
@property (readonly) NSString *AMSymbol, *PMSymbol;
+ (NSString *)localizedStringFromDate:(NSDate *)date dateStyle:(NSDateFormatterStyle)dateStyle
                            timeStyle:(NSDateFormatterStyle)timeStyle;
+ (NSString *)dateFormatFromTemplate:(NSString *)format options:(NSUInteger)options locale:(NSLocale *)locale;
- (void)setLocalizedDateFormatFromTemplate:(NSString *)format;
- (NSString *)stringFromDate:(NSDate *)date;
- (NSDate *)dateFromString:(NSString *)string;
@end

typedef NSUInteger NSISO8601DateFormatOptions;
enum {
    NSISO8601DateFormatWithYear = 1 << 0, NSISO8601DateFormatWithMonth = 1 << 1,
    NSISO8601DateFormatWithDay = 1 << 4, NSISO8601DateFormatWithTime = 1 << 5,
    NSISO8601DateFormatWithTimeZone = 1 << 6, NSISO8601DateFormatWithSpaceBetweenDateAndTime = 1 << 7,
    NSISO8601DateFormatWithDashSeparatorInDate = 1 << 8, NSISO8601DateFormatWithColonSeparatorInTime = 1 << 9,
    NSISO8601DateFormatWithColonSeparatorInTimeZone = 1 << 10, NSISO8601DateFormatWithFractionalSeconds = 1 << 11,
    NSISO8601DateFormatWithFullDate = NSISO8601DateFormatWithYear | NSISO8601DateFormatWithMonth |
        NSISO8601DateFormatWithDay | NSISO8601DateFormatWithDashSeparatorInDate,
    NSISO8601DateFormatWithFullTime = NSISO8601DateFormatWithTime | NSISO8601DateFormatWithTimeZone |
        NSISO8601DateFormatWithColonSeparatorInTime | NSISO8601DateFormatWithColonSeparatorInTimeZone,
    NSISO8601DateFormatWithInternetDateTime = NSISO8601DateFormatWithFullDate | NSISO8601DateFormatWithFullTime
};
@interface NSISO8601DateFormatter : NSFormatter
@property (copy) NSTimeZone *timeZone;
@property NSISO8601DateFormatOptions formatOptions;
+ (NSString *)stringFromDate:(NSDate *)date timeZone:(NSTimeZone *)zone formatOptions:(NSISO8601DateFormatOptions)options;
- (NSString *)stringFromDate:(NSDate *)date;
- (NSDate *)dateFromString:(NSString *)string;
@end
#endif
#endif
