#ifndef ALCHEMY_NSPROPERTYLIST_H
#define ALCHEMY_NSPROPERTYLIST_H
#include "Foundation.h"
#ifdef __OBJC__
@class NSInputStream, NSOutputStream;
typedef NS_ENUM(NSUInteger, NSPropertyListFormat) {
    NSPropertyListOpenStepFormat = 1, NSPropertyListXMLFormat_v1_0 = 100, NSPropertyListBinaryFormat_v1_0 = 200
};
typedef NS_OPTIONS(NSUInteger, NSPropertyListMutabilityOptions) {
    NSPropertyListImmutable = 0, NSPropertyListMutableContainers = 1, NSPropertyListMutableContainersAndLeaves = 2
};
typedef NSPropertyListMutabilityOptions NSPropertyListReadOptions;
typedef NSUInteger NSPropertyListWriteOptions;
enum {
    NSPropertyListReadCorruptError = 3840, NSPropertyListReadUnknownVersionError = 3841,
    NSPropertyListReadStreamError = 3842, NSPropertyListWriteStreamError = 3851
};
@interface NSPropertyListSerialization : NSObject
+ (BOOL)propertyList:(id)plist isValidForFormat:(NSPropertyListFormat)format;
+ (NSData *)dataWithPropertyList:(id)plist format:(NSPropertyListFormat)format
                         options:(NSPropertyListWriteOptions)options error:(NSError **)error;
+ (id)propertyListWithData:(NSData *)data options:(NSPropertyListReadOptions)options
                    format:(NSPropertyListFormat *)format error:(NSError **)error;
+ (NSInteger)writePropertyList:(id)plist toStream:(NSOutputStream *)stream format:(NSPropertyListFormat)format
                       options:(NSPropertyListWriteOptions)options error:(NSError **)error;
+ (id)propertyListWithStream:(NSInputStream *)stream options:(NSPropertyListReadOptions)options
                      format:(NSPropertyListFormat *)format error:(NSError **)error;
+ (NSData *)dataFromPropertyList:(id)plist format:(NSPropertyListFormat)format errorDescription:(NSString **)error;
+ (id)propertyListFromData:(NSData *)data mutabilityOption:(NSPropertyListMutabilityOptions)options
                    format:(NSPropertyListFormat *)format errorDescription:(NSString **)error;
@end
#endif
#endif
