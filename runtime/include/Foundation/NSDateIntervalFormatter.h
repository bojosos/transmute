#ifndef ALCHEMY_NSDATEINTERVALFORMATTER_H
#define ALCHEMY_NSDATEINTERVALFORMATTER_H
#include "Foundation.h"
#ifdef __OBJC__
@class NSTimeZone, NSCalendar, NSDateInterval;
typedef NS_ENUM(NSUInteger, NSDateIntervalFormatterStyle) {
    NSDateIntervalFormatterNoStyle = 0, NSDateIntervalFormatterShortStyle = 1,
    NSDateIntervalFormatterMediumStyle = 2, NSDateIntervalFormatterLongStyle = 3,
    NSDateIntervalFormatterFullStyle = 4
};
@interface NSDateIntervalFormatter : NSFormatter
@property NSDateIntervalFormatterStyle dateStyle;
@property NSDateIntervalFormatterStyle timeStyle;
@property (copy) NSString *dateTemplate;
@property (copy) NSLocale *locale;
@property (copy) NSTimeZone *timeZone;
@property (copy) NSCalendar *calendar;
- (NSString *)stringFromDate:(NSDate *)start toDate:(NSDate *)end;
- (NSString *)stringFromDateInterval:(NSDateInterval *)interval;
@end
#endif
#endif
