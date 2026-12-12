#ifndef ALCHEMY_NSPOINTERARRAY_H
#define ALCHEMY_NSPOINTERARRAY_H
#include "NSPointerFunctions.h"
#include "Foundation.h"
#ifdef __OBJC__
@interface NSPointerArray : NSObject <NSCopying, NSFastEnumeration>
+ (instancetype)strongObjectsPointerArray;
+ (instancetype)weakObjectsPointerArray;
+ (instancetype)pointerArrayWithOptions:(NSPointerFunctionsOptions)options;
- (instancetype)initWithOptions:(NSPointerFunctionsOptions)options;
@property NSUInteger count;
@property(readonly, copy) NSArray *allObjects;
- (void *)pointerAtIndex:(NSUInteger)index;
- (void)addPointer:(void *)pointer;
- (void)insertPointer:(void *)pointer atIndex:(NSUInteger)index;
- (void)removePointerAtIndex:(NSUInteger)index;
- (void)replacePointerAtIndex:(NSUInteger)index withPointer:(void *)pointer;
- (void)compact;
@end
#endif
#endif
