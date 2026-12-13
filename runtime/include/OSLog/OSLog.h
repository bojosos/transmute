#ifndef ALCHEMY_OSLOG_FRAMEWORK_H
#define ALCHEMY_OSLOG_FRAMEWORK_H

#include <os/log.h>
#ifdef __OBJC__
#import <Foundation/Foundation.h>

typedef NS_ENUM(NSInteger, OSLogStoreScope) {
    OSLogStoreSystem = 0, OSLogStoreCurrentProcessIdentifier = 1
};
typedef NS_ENUM(NSInteger, OSLogEntryLogLevel) {
    OSLogEntryLogLevelUndefined = 0, OSLogEntryLogLevelDebug, OSLogEntryLogLevelInfo,
    OSLogEntryLogLevelNotice, OSLogEntryLogLevelError, OSLogEntryLogLevelFault
};
typedef NS_ENUM(NSInteger, OSLogEntryStoreCategory) {
    OSLogEntryStoreCategoryUndefined = 0, OSLogEntryStoreCategoryMetadata,
    OSLogEntryStoreCategoryShortTerm, OSLogEntryStoreCategoryLongTermAuto
};
typedef NS_OPTIONS(NSUInteger, OSLogEnumeratorOptions) { OSLogEnumeratorReverse = 1 };

@interface OSLogEntry : NSObject
@property(readonly) NSString *composedMessage;
@property(readonly) NSDate *date;
@property(readonly) OSLogEntryStoreCategory storeCategory;
@end
@protocol OSLogEntryFromProcess <NSObject>
@property(readonly) NSString *process;
@property(readonly) int processIdentifier;
@property(readonly) uint64_t threadIdentifier;
@property(readonly) uint64_t activityIdentifier;
@property(readonly) NSString *sender;
@end
@protocol OSLogEntryWithPayload <NSObject>
@property(readonly) NSString *subsystem;
@property(readonly) NSString *category;
@property(readonly) NSString *formatString;
@end
@interface OSLogEntryLog : OSLogEntry <OSLogEntryFromProcess, OSLogEntryWithPayload>
@property(readonly) OSLogEntryLogLevel level;
@end
@interface OSLogPosition : NSObject
@end
@interface OSLogEnumerator : NSEnumerator<OSLogEntry *>
@end
@interface OSLogStore : NSObject
+ (instancetype)storeWithScope:(OSLogStoreScope)scope error:(NSError **)error;
+ (instancetype)localStoreAndReturnError:(NSError **)error;
+ (instancetype)storeWithURL:(NSURL *)url error:(NSError **)error;
- (OSLogPosition *)positionWithDate:(NSDate *)date;
- (OSLogPosition *)positionWithTimeIntervalSinceEnd:(NSTimeInterval)seconds;
- (OSLogPosition *)positionWithTimeIntervalSinceLatestBoot:(NSTimeInterval)seconds;
- (OSLogEnumerator *)entriesEnumeratorAndReturnError:(NSError **)error;
- (OSLogEnumerator *)entriesEnumeratorWithOptions:(OSLogEnumeratorOptions)options
                                         position:(OSLogPosition *)position
                                        predicate:(NSPredicate *)predicate
                                            error:(NSError **)error;
@end
#endif
#endif
