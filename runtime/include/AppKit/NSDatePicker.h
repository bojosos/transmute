#ifndef ALCHEMY_NSDATEPICKER_H
#define ALCHEMY_NSDATEPICKER_H
#include "NSControl.h"
#ifdef __OBJC__
typedef NS_ENUM(NSUInteger, NSDatePickerStyle) {
    NSDatePickerStyleTextFieldAndStepper = 0, NSDatePickerStyleTextField = 2
};
typedef NS_OPTIONS(NSUInteger, NSDatePickerElementFlags) {
    NSDatePickerElementFlagHourMinute = 0x000c, NSDatePickerElementFlagHourMinuteSecond = 0x000e,
    NSDatePickerElementFlagYearMonth = 0x00c0, NSDatePickerElementFlagYearMonthDay = 0x00e0
};
@class NSDatePickerCell;
@protocol NSDatePickerCellDelegate <NSObject>
@optional
- (void)datePickerCell:(NSDatePickerCell *)cell validateProposedDateValue:(NSDate **)date timeInterval:(NSTimeInterval *)interval;
@end
@interface NSDatePickerCell : NSActionCell
@property (copy) NSDate *dateValue;
@property (copy) NSDate *minDate;
@property (copy) NSDate *maxDate;
@property NSTimeInterval timeInterval;
@property NSDatePickerStyle datePickerStyle;
@property NSDatePickerElementFlags datePickerElements;
@property (copy) NSCalendar *calendar;
@property (copy) NSLocale *locale;
@property (copy) NSTimeZone *timeZone;
@property (assign) id<NSDatePickerCellDelegate> delegate;
@end
@interface NSDatePicker : NSControl
@property (copy) NSDate *dateValue;
@property (copy) NSDate *minDate;
@property (copy) NSDate *maxDate;
@property NSTimeInterval timeInterval;
@property NSDatePickerStyle datePickerStyle;
@property NSDatePickerElementFlags datePickerElements;
@property (copy) NSCalendar *calendar;
@property (copy) NSLocale *locale;
@property (copy) NSTimeZone *timeZone;
@property (assign) id<NSDatePickerCellDelegate> delegate;
@end
#endif
#endif
