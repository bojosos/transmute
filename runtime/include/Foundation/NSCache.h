#ifndef ALCHEMY_NSCACHE_H
#define ALCHEMY_NSCACHE_H
#include "Foundation.h"
#ifdef __OBJC__
@protocol NSCacheDelegate;
@interface NSCache<KeyType, ObjectType> : NSObject
@property(copy) NSString *name;
@property(assign) id<NSCacheDelegate> delegate;
@property NSUInteger countLimit;
@property NSUInteger totalCostLimit;
@property BOOL evictsObjectsWithDiscardedContent;
- (ObjectType)objectForKey:(KeyType)key;
- (void)setObject:(ObjectType)object forKey:(KeyType)key;
- (void)setObject:(ObjectType)object forKey:(KeyType)key cost:(NSUInteger)cost;
- (void)removeObjectForKey:(KeyType)key;
- (void)removeAllObjects;
@end

@protocol NSCacheDelegate <NSObject>
@optional
- (void)cache:(NSCache *)cache willEvictObject:(id)object;
@end
#endif
#endif
