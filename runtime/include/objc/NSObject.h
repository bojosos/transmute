/* MIT-licensed, project-authored declarations for Alchemy's bounded guest ABI. */
#ifndef ALCHEMY_OBJC_H
#define ALCHEMY_OBJC_H
#include "objc.h"
#ifdef __OBJC__
@class NSString;
struct _NSZone;
@protocol NSObject
- (Class)class;
- (Class)superclass;
- (instancetype)self;
- (instancetype)retain;
- (oneway void)release;
- (instancetype)autorelease;
- (unsigned long)retainCount;
- (BOOL)isEqual:(id)object;
- (unsigned long)hash;
- (NSString *)description;
- (BOOL)respondsToSelector:(SEL)selector;
- (BOOL)isKindOfClass:(Class)cls;
- (BOOL)isMemberOfClass:(Class)cls;
- (BOOL)conformsToProtocol:(Protocol *)protocol;
- (id)performSelector:(SEL)selector;
- (id)performSelector:(SEL)selector withObject:(id)object;
- (id)performSelector:(SEL)selector withObject:(id)first withObject:(id)second;
@end
__attribute__((objc_root_class))
@interface NSObject <NSObject> { Class isa; }
+ (instancetype)alloc;
+ (instancetype)allocWithZone:(struct _NSZone *)zone;
+ (instancetype)new;
+ (Class)class;
+ (Class)superclass;
+ (BOOL)instancesRespondToSelector:(SEL)selector;
+ (BOOL)isSubclassOfClass:(Class)cls;
+ (BOOL)conformsToProtocol:(Protocol *)protocol;
- (instancetype)init;
- (void)dealloc;
- (id)copy;
- (id)mutableCopy;
- (IMP)methodForSelector:(SEL)selector;
@end
#endif
#endif
