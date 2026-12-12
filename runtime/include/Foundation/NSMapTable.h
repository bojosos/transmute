#ifndef ALCHEMY_NSMAPTABLE_H
#define ALCHEMY_NSMAPTABLE_H
#include "NSPointerFunctions.h"
#include "Foundation.h"
#ifdef __OBJC__
typedef NSUInteger NSMapTableOptions;
enum {
    NSMapTableStrongMemory = NSPointerFunctionsStrongMemory,
    NSMapTableZeroingWeakMemory = NSPointerFunctionsZeroingWeakMemory,
    NSMapTableWeakMemory = NSPointerFunctionsWeakMemory,
    NSMapTableCopyIn = NSPointerFunctionsCopyIn,
    NSMapTableObjectPointerPersonality = NSPointerFunctionsObjectPointerPersonality
};

@interface NSMapTable<KeyType, ObjectType> : NSObject <NSCopying, NSFastEnumeration>
+ (instancetype)strongToStrongObjectsMapTable;
+ (instancetype)strongToWeakObjectsMapTable;
+ (instancetype)weakToStrongObjectsMapTable;
+ (instancetype)weakToWeakObjectsMapTable;
+ (instancetype)mapTableWithKeyOptions:(NSPointerFunctionsOptions)keyOptions
                         valueOptions:(NSPointerFunctionsOptions)valueOptions;
- (instancetype)initWithKeyOptions:(NSPointerFunctionsOptions)keyOptions
                      valueOptions:(NSPointerFunctionsOptions)valueOptions capacity:(NSUInteger)capacity;
@property(readonly) NSUInteger count;
- (ObjectType)objectForKey:(KeyType)key;
- (void)setObject:(ObjectType)object forKey:(KeyType)key;
- (void)removeObjectForKey:(KeyType)key;
- (void)removeAllObjects;
- (NSEnumerator<KeyType> *)keyEnumerator;
- (NSEnumerator<ObjectType> *)objectEnumerator;
- (NSDictionary<KeyType, ObjectType> *)dictionaryRepresentation;
@end
#endif
#endif
