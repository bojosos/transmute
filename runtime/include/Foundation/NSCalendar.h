#ifndef ALCHEMY_NSCALENDAR_H
#define ALCHEMY_NSCALENDAR_H
#include "Foundation.h"
#ifdef __OBJC__
@class NSDateComponents, NSTimeZone;
typedef NSString *NSCalendarIdentifier;
FOUNDATION_EXPORT NSCalendarIdentifier const NSCalendarIdentifierGregorian;
FOUNDATION_EXPORT NSCalendarIdentifier const NSCalendarIdentifierISO8601;
FOUNDATION_EXPORT NSCalendarIdentifier const NSGregorianCalendar;

typedef NSUInteger NSCalendarUnit;
enum {
    NSCalendarUnitEra = 1 << 1, NSCalendarUnitYear = 1 << 2, NSCalendarUnitMonth = 1 << 3,
    NSCalendarUnitDay = 1 << 4, NSCalendarUnitHour = 1 << 5, NSCalendarUnitMinute = 1 << 6,
    NSCalendarUnitSecond = 1 << 7, NSCalendarUnitWeekday = 1 << 9, NSCalendarUnitWeekdayOrdinal = 1 << 10,
    NSCalendarUnitQuarter = 1 << 11, NSCalendarUnitWeekOfMonth = 1 << 12, NSCalendarUnitWeekOfYear = 1 << 13,
    NSCalendarUnitYearForWeekOfYear = 1 << 14, NSCalendarUnitNanosecond = 1 << 15,
    NSCalendarUnitCalendar = 1 << 20, NSCalendarUnitTimeZone = 1 << 21,
    NSEraCalendarUnit = NSCalendarUnitEra, NSYearCalendarUnit = NSCalendarUnitYear,
    NSMonthCalendarUnit = NSCalendarUnitMonth, NSDayCalendarUnit = NSCalendarUnitDay,
    NSHourCalendarUnit = NSCalendarUnitHour, NSMinuteCalendarUnit = NSCalendarUnitMinute,
    NSSecondCalendarUnit = NSCalendarUnitSecond, NSWeekdayCalendarUnit = NSCalendarUnitWeekday,
    NSWeekdayOrdinalCalendarUnit = NSCalendarUnitWeekdayOrdinal, NSQuarterCalendarUnit = NSCalendarUnitQuarter,
    NSWeekOfMonthCalendarUnit = NSCalendarUnitWeekOfMonth, NSWeekOfYearCalendarUnit = NSCalendarUnitWeekOfYear,
    NSYearForWeekOfYearCalendarUnit = NSCalendarUnitYearForWeekOfYear
};
typedef NSUInteger NSCalendarOptions;
enum { NSCalendarMatchStrictly = 1 << 1, NSCalendarSearchBackwards = 1 << 2 };
#define NSDateComponentUndefined NSIntegerMax

@interface NSCalendar : NSObject <NSCopying>
+ (NSCalendar *)currentCalendar;
+ (NSCalendar *)autoupdatingCurrentCalendar;
+ (NSCalendar *)calendarWithIdentifier:(NSCalendarIdentifier)identifier;
- (instancetype)initWithCalendarIdentifier:(NSCalendarIdentifier)identifier;
@property (readonly) NSCalendarIdentifier calendarIdentifier;
@property (copy) NSTimeZone *timeZone;
@property (copy) NSLocale *locale;
@property NSUInteger firstWeekday;
@property NSUInteger minimumDaysInFirstWeek;
- (NSDate *)dateFromComponents:(NSDateComponents *)components;
- (NSDate *)dateWithEra:(NSInteger)era year:(NSInteger)year month:(NSInteger)month day:(NSInteger)day
                   hour:(NSInteger)hour minute:(NSInteger)minute second:(NSInteger)second nanosecond:(NSInteger)nanosecond;
- (NSInteger)component:(NSCalendarUnit)unit fromDate:(NSDate *)date;
- (NSDateComponents *)components:(NSCalendarUnit)units fromDate:(NSDate *)date;
- (NSDateComponents *)componentsInTimeZone:(NSTimeZone *)zone fromDate:(NSDate *)date;
- (NSDateComponents *)components:(NSCalendarUnit)units fromDate:(NSDate *)fromDate toDate:(NSDate *)toDate
                         options:(NSCalendarOptions)options;
- (NSDate *)dateByAddingComponents:(NSDateComponents *)components toDate:(NSDate *)date options:(NSCalendarOptions)options;
- (NSDate *)dateByAddingUnit:(NSCalendarUnit)unit value:(NSInteger)value toDate:(NSDate *)date options:(NSCalendarOptions)options;
- (NSDate *)dateBySettingHour:(NSInteger)hour minute:(NSInteger)minute second:(NSInteger)second
                       ofDate:(NSDate *)date options:(NSCalendarOptions)options;
- (NSRange)rangeOfUnit:(NSCalendarUnit)smaller inUnit:(NSCalendarUnit)larger forDate:(NSDate *)date;
- (NSUInteger)ordinalityOfUnit:(NSCalendarUnit)smaller inUnit:(NSCalendarUnit)larger forDate:(NSDate *)date;
- (NSComparisonResult)compareDate:(NSDate *)first toDate:(NSDate *)second toUnitGranularity:(NSCalendarUnit)unit;
- (NSDate *)startOfDayForDate:(NSDate *)date;
- (BOOL)isDate:(NSDate *)first inSameDayAsDate:(NSDate *)second;
- (BOOL)isDateInToday:(NSDate *)date;
- (BOOL)isDateInYesterday:(NSDate *)date;
- (BOOL)isDateInTomorrow:(NSDate *)date;
- (BOOL)isDateInWeekend:(NSDate *)date;
- (BOOL)date:(NSDate *)date matchesComponents:(NSDateComponents *)components;
- (NSDate *)nextDateAfterDate:(NSDate *)date matchingComponents:(NSDateComponents *)components options:(NSCalendarOptions)options;
- (NSDate *)nextDateAfterDate:(NSDate *)date matchingUnit:(NSCalendarUnit)unit value:(NSInteger)value options:(NSCalendarOptions)options;
- (NSDate *)nextDateAfterDate:(NSDate *)date matchingHour:(NSInteger)hour minute:(NSInteger)minute
                       second:(NSInteger)second options:(NSCalendarOptions)options;
#ifdef __BLOCKS__
- (void)enumerateDatesStartingAfterDate:(NSDate *)date matchingComponents:(NSDateComponents *)components
                                options:(NSCalendarOptions)options usingBlock:(void (^)(NSDate *, BOOL, BOOL *))block;
#endif
@end

@interface NSDateComponents : NSObject <NSCopying>
@property (copy) NSCalendar *calendar;
@property (copy) NSTimeZone *timeZone;
@property NSInteger era, year, month, day, hour, minute, second, nanosecond;
@property NSInteger weekday, weekdayOrdinal, quarter, weekOfMonth, weekOfYear, yearForWeekOfYear;
@property (getter=isLeapMonth) BOOL leapMonth;
@property (readonly) NSDate *date;
@property (readonly, getter=isValidDate) BOOL validDate;
- (NSInteger)valueForComponent:(NSCalendarUnit)unit;
- (void)setValue:(NSInteger)value forComponent:(NSCalendarUnit)unit;
@end
#endif
#endif
