#ifndef ALCHEMY_NSNUMBERFORMATTER_H
#define ALCHEMY_NSNUMBERFORMATTER_H
#include "Foundation.h"
#ifdef __OBJC__
typedef NS_ENUM(NSUInteger, NSNumberFormatterStyle) {
    NSNumberFormatterNoStyle = 0, NSNumberFormatterDecimalStyle = 1,
    NSNumberFormatterCurrencyStyle = 2, NSNumberFormatterPercentStyle = 3
};
typedef NS_ENUM(NSUInteger, NSNumberFormatterRoundingMode) {
    NSNumberFormatterRoundCeiling = 0, NSNumberFormatterRoundFloor = 1,
    NSNumberFormatterRoundDown = 2, NSNumberFormatterRoundUp = 3,
    NSNumberFormatterRoundHalfEven = 4, NSNumberFormatterRoundHalfDown = 5,
    NSNumberFormatterRoundHalfUp = 6
};
@interface NSNumberFormatter : NSFormatter
+ (NSString *)localizedStringFromNumber:(NSNumber *)number numberStyle:(NSNumberFormatterStyle)style;
- (NSString *)stringFromNumber:(NSNumber *)number;
- (NSNumber *)numberFromString:(NSString *)string;
- (BOOL)getObjectValue:(id *)object forString:(NSString *)string range:(NSRange *)range error:(NSError **)error;
@property NSNumberFormatterStyle numberStyle;
@property (copy) NSLocale *locale;
@property BOOL allowsFloats;
@property BOOL usesGroupingSeparator;
@property NSUInteger groupingSize;
@property NSUInteger minimumIntegerDigits;
@property NSUInteger maximumIntegerDigits;
@property NSUInteger minimumFractionDigits;
@property NSUInteger maximumFractionDigits;
@property NSNumberFormatterRoundingMode roundingMode;
@property (copy) NSNumber *roundingIncrement;
@property (copy) NSNumber *multiplier;
@property (copy) NSString *currencySymbol;
@property (copy) NSString *decimalSeparator;
@property (copy) NSString *groupingSeparator;
@property (copy) NSString *positivePrefix;
@property (copy) NSString *positiveSuffix;
@property (copy) NSString *negativePrefix;
@property (copy) NSString *negativeSuffix;
@property (copy) NSString *zeroSymbol;
@end
#endif
#endif
