#ifndef ALCHEMY_NSBYTECOUNTFORMATTER_H
#define ALCHEMY_NSBYTECOUNTFORMATTER_H
#include "Foundation.h"
#ifdef __OBJC__
typedef NS_ENUM(NSInteger, NSByteCountFormatterCountStyle) {
    NSByteCountFormatterCountStyleFile = 0, NSByteCountFormatterCountStyleMemory = 1,
    NSByteCountFormatterCountStyleDecimal = 2, NSByteCountFormatterCountStyleBinary = 3
};
typedef NS_OPTIONS(NSUInteger, NSByteCountFormatterUnits) {
    NSByteCountFormatterUseDefault = 0, NSByteCountFormatterUseBytes = 1,
    NSByteCountFormatterUseKB = 2, NSByteCountFormatterUseMB = 4, NSByteCountFormatterUseGB = 8,
    NSByteCountFormatterUseTB = 16, NSByteCountFormatterUsePB = 32, NSByteCountFormatterUseEB = 64,
    NSByteCountFormatterUseZB = 128, NSByteCountFormatterUseYBOrHigher = 0xff00,
    NSByteCountFormatterUseAll = 0xffff
};
@interface NSByteCountFormatter : NSFormatter
+ (NSString *)stringFromByteCount:(long long)byteCount countStyle:(NSByteCountFormatterCountStyle)style;
- (NSString *)stringFromByteCount:(long long)byteCount;
@property NSByteCountFormatterCountStyle countStyle;
@property NSByteCountFormatterUnits allowedUnits;
@property BOOL allowsNonnumericFormatting;
@property BOOL includesUnit;
@property BOOL includesCount;
@property BOOL includesActualByteCount;
@property (getter=isAdaptive) BOOL adaptive;
@property BOOL zeroPadsFractionDigits;
@end
#endif
#endif
