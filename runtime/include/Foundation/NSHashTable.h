#ifndef ALCHEMY_NSHASHTABLE_H
#define ALCHEMY_NSHASHTABLE_H
#include "NSPointerFunctions.h"
#include "Foundation.h"
#ifdef __OBJC__
typedef NSUInteger NSHashTableOptions;
enum {
    NSHashTableStrongMemory = NSPointerFunctionsStrongMemory,
    NSHashTableZeroingWeakMemory = NSPointerFunctionsZeroingWeakMemory,
    NSHashTableWeakMemory = NSPointerFunctionsWeakMemory,
    NSHashTableCopyIn = NSPointerFunctionsCopyIn,
    NSHashTableObjectPointerPersonality = NSPointerFunctionsObjectPointerPersonality
};

@interface NSHashTable<ObjectType> : NSObject <NSCopying, NSFastEnumeration>
+ (instancetype)hashTableWithOptions:(NSPointerFunctionsOptions)options;
+ (instancetype)weakObjectsHashTable;
- (instancetype)initWithOptions:(NSPointerFunctionsOptions)options capacity:(NSUInteger)capacity;
@property(readonly) NSUInteger count;
@property(readonly, copy) NSArray<ObjectType> *allObjects;
@property(readonly) ObjectType anyObject;
@property(readonly, copy) NSSet<ObjectType> *setRepresentation;
- (NSEnumerator<ObjectType> *)objectEnumerator;
- (ObjectType)member:(ObjectType)object;
- (BOOL)containsObject:(ObjectType)object;
- (void)addObject:(ObjectType)object;
- (void)removeObject:(ObjectType)object;
- (void)removeAllObjects;
- (void)unionHashTable:(NSHashTable<ObjectType> *)other;
- (void)minusHashTable:(NSHashTable<ObjectType> *)other;
- (void)intersectHashTable:(NSHashTable<ObjectType> *)other;
@end
#endif
#endif
