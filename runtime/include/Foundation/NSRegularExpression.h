#ifndef ALCHEMY_NSREGULAREXPRESSION_H
#define ALCHEMY_NSREGULAREXPRESSION_H
#include "Foundation.h"
#ifdef __OBJC__
@class NSRegularExpression;
typedef NSUInteger NSRegularExpressionOptions;
enum {
    NSRegularExpressionCaseInsensitive = 1, NSRegularExpressionAllowCommentsAndWhitespace = 2,
    NSRegularExpressionIgnoreMetacharacters = 4, NSRegularExpressionDotMatchesLineSeparators = 8,
    NSRegularExpressionAnchorsMatchLines = 16, NSRegularExpressionUseUnixLineSeparators = 32,
    NSRegularExpressionUseUnicodeWordBoundaries = 64
};
typedef NSUInteger NSMatchingOptions;
enum {
    NSMatchingReportProgress = 1, NSMatchingReportCompletion = 2, NSMatchingAnchored = 4,
    NSMatchingWithTransparentBounds = 8, NSMatchingWithoutAnchoringBounds = 16
};
typedef NSUInteger NSMatchingFlags;
enum {
    NSMatchingProgress = 1, NSMatchingCompleted = 2, NSMatchingHitEnd = 4,
    NSMatchingRequiredEnd = 8, NSMatchingInternalError = 16
};
typedef uint64_t NSTextCheckingType;
enum { NSTextCheckingTypeRegularExpression = 1 << 10 };
@interface NSTextCheckingResult : NSObject <NSCopying>
@property (readonly) NSTextCheckingType resultType;
@property (readonly) NSRange range;
@property (readonly) NSUInteger numberOfRanges;
@property (readonly) NSRegularExpression *regularExpression;
- (NSRange)rangeAtIndex:(NSUInteger)index;
- (NSRange)rangeWithName:(NSString *)name;
- (NSTextCheckingResult *)resultByAdjustingRangesWithOffset:(NSInteger)offset;
@end
@interface NSRegularExpression : NSObject <NSCopying>
+ (instancetype)regularExpressionWithPattern:(NSString *)pattern options:(NSRegularExpressionOptions)options error:(NSError **)error;
- (instancetype)initWithPattern:(NSString *)pattern options:(NSRegularExpressionOptions)options error:(NSError **)error;
+ (NSString *)escapedPatternForString:(NSString *)string;
+ (NSString *)escapedTemplateForString:(NSString *)string;
@property (readonly) NSString *pattern;
@property (readonly) NSRegularExpressionOptions options;
@property (readonly) NSUInteger numberOfCaptureGroups;
- (NSTextCheckingResult *)firstMatchInString:(NSString *)string options:(NSMatchingOptions)options range:(NSRange)range;
- (NSRange)rangeOfFirstMatchInString:(NSString *)string options:(NSMatchingOptions)options range:(NSRange)range;
- (NSArray<NSTextCheckingResult *> *)matchesInString:(NSString *)string options:(NSMatchingOptions)options range:(NSRange)range;
- (NSUInteger)numberOfMatchesInString:(NSString *)string options:(NSMatchingOptions)options range:(NSRange)range;
#ifdef __BLOCKS__
- (void)enumerateMatchesInString:(NSString *)string options:(NSMatchingOptions)options range:(NSRange)range
                      usingBlock:(void (^)(NSTextCheckingResult *result, NSMatchingFlags flags, BOOL *stop))block;
#endif
- (NSString *)stringByReplacingMatchesInString:(NSString *)string options:(NSMatchingOptions)options
                                         range:(NSRange)range withTemplate:(NSString *)replacement;
- (NSUInteger)replaceMatchesInString:(NSMutableString *)string options:(NSMatchingOptions)options
                              range:(NSRange)range withTemplate:(NSString *)replacement;
- (NSString *)replacementStringForResult:(NSTextCheckingResult *)result inString:(NSString *)string
                                   offset:(NSInteger)offset template:(NSString *)replacement;
@end
#endif
#endif
