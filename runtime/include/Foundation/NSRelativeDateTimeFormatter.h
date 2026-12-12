#ifndef ALCHEMY_NSRELATIVEDATETIMEFORMATTER_H
#define ALCHEMY_NSRELATIVEDATETIMEFORMATTER_H
#include "Foundation.h"
#ifdef __OBJC__
@class NSDateComponents;
typedef NS_ENUM(NSInteger, NSRelativeDateTimeFormatterStyle) {
    NSRelativeDateTimeFormatterStyleNumeric = 0, NSRelativeDateTimeFormatterStyleNamed = 1
};
typedef NS_ENUM(NSInteger, NSRelativeDateTimeFormatterUnitsStyle) {
    NSRelativeDateTimeFormatterUnitsStyleFull = 0, NSRelativeDateTimeFormatterUnitsStyleSpellOut = 1,
    NSRelativeDateTimeFormatterUnitsStyleShort = 2, NSRelativeDateTimeFormatterUnitsStyleAbbreviated = 3
};
@interface NSRelativeDateTimeFormatter : NSFormatter
@property NSRelativeDateTimeFormatterStyle dateTimeStyle;
@property NSRelativeDateTimeFormatterUnitsStyle unitsStyle;
- (NSString *)localizedStringForDate:(NSDate *)date relativeToDate:(NSDate *)referenceDate;
- (NSString *)localizedStringFromDateComponents:(NSDateComponents *)components;
- (NSString *)localizedStringFromTimeInterval:(NSTimeInterval)interval;
@end
#endif
#endif
