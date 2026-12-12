#ifndef ALCHEMY_NSSCANNER_H
#define ALCHEMY_NSSCANNER_H
#include "Foundation.h"
#ifdef __OBJC__
@interface NSScanner : NSObject <NSCopying>
+ (instancetype)scannerWithString:(NSString *)string;
+ (instancetype)localizedScannerWithString:(NSString *)string;
- (instancetype)initWithString:(NSString *)string;
@property (readonly) NSString *string;
@property NSUInteger scanLocation;
@property (copy) NSCharacterSet *charactersToBeSkipped;
@property BOOL caseSensitive;
@property (strong) id locale;
@property (readonly, getter=isAtEnd) BOOL atEnd;
- (BOOL)scanString:(NSString *)string intoString:(NSString **)result;
- (BOOL)scanUpToString:(NSString *)string intoString:(NSString **)result;
- (BOOL)scanCharactersFromSet:(NSCharacterSet *)set intoString:(NSString **)result;
- (BOOL)scanUpToCharactersFromSet:(NSCharacterSet *)set intoString:(NSString **)result;
- (BOOL)scanInt:(int *)value;
- (BOOL)scanInteger:(NSInteger *)value;
- (BOOL)scanLongLong:(long long *)value;
- (BOOL)scanUnsignedLongLong:(unsigned long long *)value;
- (BOOL)scanHexInt:(unsigned int *)value;
- (BOOL)scanHexLongLong:(unsigned long long *)value;
- (BOOL)scanDouble:(double *)value;
- (BOOL)scanFloat:(float *)value;
@end
#endif
#endif
