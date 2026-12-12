#ifndef ALCHEMY_NSLISTFORMATTER_H
#define ALCHEMY_NSLISTFORMATTER_H
#include "Foundation.h"
#ifdef __OBJC__
@interface NSListFormatter : NSFormatter
@property (copy) NSLocale *locale;
@property (copy) NSFormatter *itemFormatter;
+ (NSString *)localizedStringByJoiningStrings:(NSArray<NSString *> *)strings;
- (NSString *)stringFromItems:(NSArray *)items;
@end
#endif
#endif
