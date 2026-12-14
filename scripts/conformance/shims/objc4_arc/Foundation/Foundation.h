/* Declarations only. Alchemy provides the implementations at run time. */
#pragma once
#include <math.h>
#include <stdio.h>
#import <objc/NSObject.h>
#import <CoreFoundation/CoreFoundation.h>

@class NSData, NSError, NSEnumerator, NSDictionary;
typedef NSUInteger NSStringEncoding;
enum { NSNotFound = __LONG_MAX__, NSUTF8StringEncoding = 4 };

@interface NSBundle : NSObject
@end
@interface NSException : NSObject
- (instancetype)initWithName:(NSString *)name reason:(NSString *)reason userInfo:(NSDictionary *)info;
@end
@interface NSObject (NSKeyValueObserverRegistration)
- (void)addObserver:(NSObject *)observer forKeyPath:(NSString *)path options:(NSUInteger)options context:(void *)context;
- (void)removeObserver:(NSObject *)observer forKeyPath:(NSString *)path;
- (void)willChangeValueForKey:(NSString *)key;
- (void)didChangeValueForKey:(NSString *)key;
@end
@interface NSAutoreleasePool : NSObject
@end
@interface NSThread : NSObject
+ (NSThread *)currentThread;
@end
typedef struct _NSOperatingSystemVersion {
    NSInteger majorVersion, minorVersion, patchVersion;
} NSOperatingSystemVersion;
@interface NSProcessInfo : NSObject
+ (NSProcessInfo *)processInfo;
- (NSOperatingSystemVersion)operatingSystemVersion;
@end

typedef struct {
    unsigned long state;
    __unsafe_unretained id *itemsPtr;
    unsigned long *mutationsPtr;
    unsigned long extra[5];
} NSFastEnumerationState;

@protocol NSFastEnumeration
- (NSUInteger)countByEnumeratingWithState:(NSFastEnumerationState *)state
                                  objects:(__unsafe_unretained id *)buffer count:(NSUInteger)count;
@end

@interface NSString : NSObject
+ (instancetype)stringWithFormat:(NSString *)format, ...;
+ (instancetype)stringWithUTF8String:(const char *)text;
- (instancetype)initWithFormat:(NSString *)format, ...;
- (instancetype)initWithData:(NSData *)data encoding:(NSStringEncoding)encoding;
- (NSData *)dataUsingEncoding:(NSStringEncoding)encoding;
- (const char *)UTF8String;
- (NSUInteger)length;
- (int)intValue;
- (NSInteger)integerValue;
- (long long)longLongValue;
- (float)floatValue;
- (double)doubleValue;
- (BOOL)isEqualToString:(NSString *)other;
@end
@interface NSMutableString : NSString
- (void)setString:(NSString *)value;
@end
@interface NSData : NSObject
+ (instancetype)dataWithContentsOfFile:(NSString *)path;
@end
@interface NSFileManager : NSObject
+ (NSFileManager *)defaultManager;
- (BOOL)fileExistsAtPath:(NSString *)path;
@end
@interface NSFileHandle : NSObject
+ (NSFileHandle *)fileHandleWithStandardOutput;
- (void)writeData:(NSData *)data;
@end
@interface NSNumber : NSObject
+ (instancetype)numberWithBool:(BOOL)value;
+ (instancetype)numberWithInt:(int)value;
+ (instancetype)numberWithDouble:(double)value;
- (instancetype)initWithInt:(int)value;
- (double)doubleValue;
@end
@interface NSArray : NSObject <NSFastEnumeration>
+ (instancetype)array;
+ (instancetype)arrayWithArray:(NSArray *)source;
+ (instancetype)arrayWithObjects:(id)first, ...;
+ (instancetype)arrayWithObjects:(const __unsafe_unretained id *)values count:(NSUInteger)count;
- (NSArray *)arrayByAddingObject:(id)object;
- (NSUInteger)count;
- (NSUInteger)indexOfObject:(id)object;
- (id)objectAtIndex:(NSUInteger)index;
- (NSEnumerator *)objectEnumerator;
@end
@interface NSMutableArray : NSArray
- (void)addObject:(id)object;
- (void)replaceObjectAtIndex:(NSUInteger)index withObject:(id)object;
@end
@interface NSSet : NSObject <NSFastEnumeration>
+ (instancetype)set;
+ (instancetype)setWithObjects:(id)first, ...;
+ (instancetype)setWithArray:(NSArray *)array;
- (NSUInteger)count;
- (BOOL)containsObject:(id)object;
- (id)member:(id)object;
- (NSEnumerator *)objectEnumerator;
@end
@interface NSMutableSet : NSSet
- (void)addObject:(id)object;
@end
#import <Foundation/NSDictionary.h>
@interface NSJSONSerialization : NSObject
+ (NSData *)dataWithJSONObject:(id)object options:(NSUInteger)options error:(NSError **)error;
@end
