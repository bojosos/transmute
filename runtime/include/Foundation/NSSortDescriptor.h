#ifndef ALCHEMY_NSSORTDESCRIPTOR_H
#define ALCHEMY_NSSORTDESCRIPTOR_H
#include "Foundation.h"
#ifdef __OBJC__
@interface NSSortDescriptor : NSObject <NSCopying>
+ (instancetype)sortDescriptorWithKey:(NSString *)key ascending:(BOOL)ascending;
+ (instancetype)sortDescriptorWithKey:(NSString *)key ascending:(BOOL)ascending selector:(SEL)selector;
- (instancetype)initWithKey:(NSString *)key ascending:(BOOL)ascending;
- (instancetype)initWithKey:(NSString *)key ascending:(BOOL)ascending selector:(SEL)selector;
#ifdef __BLOCKS__
+ (instancetype)sortDescriptorWithKey:(NSString *)key ascending:(BOOL)ascending comparator:(NSComparator)comparator;
- (instancetype)initWithKey:(NSString *)key ascending:(BOOL)ascending comparator:(NSComparator)comparator;
#endif
- (NSString *)key;
- (BOOL)ascending;
- (SEL)selector;
- (NSComparisonResult)compareObject:(id)left toObject:(id)right;
- (NSSortDescriptor *)reversedSortDescriptor;
@end
#endif
#endif
