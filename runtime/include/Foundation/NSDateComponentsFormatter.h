#ifndef ALCHEMY_NSDATECOMPONENTSFORMATTER_H
#define ALCHEMY_NSDATECOMPONENTSFORMATTER_H
#include "Foundation.h"
#ifdef __OBJC__
@class NSDateComponents;
typedef NS_ENUM(NSInteger, NSDateComponentsFormatterUnitsStyle) {
    NSDateComponentsFormatterUnitsStylePositional = 0, NSDateComponentsFormatterUnitsStyleAbbreviated = 1,
    NSDateComponentsFormatterUnitsStyleShort = 2, NSDateComponentsFormatterUnitsStyleFull = 3,
    NSDateComponentsFormatterUnitsStyleSpellOut = 4, NSDateComponentsFormatterUnitsStyleBrief = 5
};
typedef NS_OPTIONS(NSUInteger, NSDateComponentsFormatterZeroFormattingBehavior) {
    NSDateComponentsFormatterZeroFormattingBehaviorNone = 0, NSDateComponentsFormatterZeroFormattingBehaviorDefault = 1,
    NSDateComponentsFormatterZeroFormattingBehaviorDropLeading = 2, NSDateComponentsFormatterZeroFormattingBehaviorDropMiddle = 4,
    NSDateComponentsFormatterZeroFormattingBehaviorDropTrailing = 8, NSDateComponentsFormatterZeroFormattingBehaviorDropAll = 14,
    NSDateComponentsFormatterZeroFormattingBehaviorPad = 0x10000
};
@interface NSDateComponentsFormatter : NSFormatter
@property NSDateComponentsFormatterUnitsStyle unitsStyle;
@property NSCalendarUnit allowedUnits;
@property NSDateComponentsFormatterZeroFormattingBehavior zeroFormattingBehavior;
@property NSInteger maximumUnitCount;
+ (NSString *)localizedStringFromDateComponents:(NSDateComponents *)components unitsStyle:(NSDateComponentsFormatterUnitsStyle)style;
- (NSString *)stringFromDateComponents:(NSDateComponents *)components;
- (NSString *)stringFromDate:(NSDate *)start toDate:(NSDate *)end;
- (NSString *)stringFromTimeInterval:(NSTimeInterval)interval;
@end
#endif
#endif
