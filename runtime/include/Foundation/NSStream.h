#ifndef ALCHEMY_NSSTREAM_H
#define ALCHEMY_NSSTREAM_H
#include "Foundation.h"
#ifdef __OBJC__
@class NSStream, NSInputStream, NSOutputStream;
typedef NSUInteger NSStreamStatus;
enum {
    NSStreamStatusNotOpen, NSStreamStatusOpening, NSStreamStatusOpen, NSStreamStatusReading,
    NSStreamStatusWriting, NSStreamStatusAtEnd, NSStreamStatusClosed, NSStreamStatusError
};
typedef NSUInteger NSStreamEvent;
enum { NSStreamEventNone = 0, NSStreamEventOpenCompleted = 1, NSStreamEventHasBytesAvailable = 2,
       NSStreamEventHasSpaceAvailable = 4, NSStreamEventErrorOccurred = 8, NSStreamEventEndEncountered = 16 };
typedef NSString *NSStreamPropertyKey;
FOUNDATION_EXPORT NSStreamPropertyKey const NSStreamDataWrittenToMemoryStreamKey;
FOUNDATION_EXPORT NSStreamPropertyKey const NSStreamFileCurrentOffsetKey;
@protocol NSStreamDelegate <NSObject>
@optional
- (void)stream:(NSStream *)stream handleEvent:(NSStreamEvent)eventCode;
@end
@interface NSStream : NSObject
+ (void)getBoundStreamsWithBufferSize:(NSUInteger)size inputStream:(NSInputStream **)input outputStream:(NSOutputStream **)output;
- (void)open;
- (void)close;
@property (assign) id<NSStreamDelegate> delegate;
@property (readonly) NSStreamStatus streamStatus;
@property (readonly) NSError *streamError;
- (id)propertyForKey:(NSStreamPropertyKey)key;
- (BOOL)setProperty:(id)property forKey:(NSStreamPropertyKey)key;
- (void)scheduleInRunLoop:(NSRunLoop *)runLoop forMode:(NSRunLoopMode)mode;
- (void)removeFromRunLoop:(NSRunLoop *)runLoop forMode:(NSRunLoopMode)mode;
@end
@interface NSInputStream : NSStream
+ (instancetype)inputStreamWithData:(NSData *)data;
+ (instancetype)inputStreamWithFileAtPath:(NSString *)path;
+ (instancetype)inputStreamWithURL:(NSURL *)url;
- (instancetype)initWithData:(NSData *)data;
- (instancetype)initWithFileAtPath:(NSString *)path;
- (instancetype)initWithURL:(NSURL *)url;
- (NSInteger)read:(uint8_t *)buffer maxLength:(NSUInteger)length;
- (BOOL)getBuffer:(uint8_t **)buffer length:(NSUInteger *)length;
@property (readonly) BOOL hasBytesAvailable;
@end
@interface NSOutputStream : NSStream
+ (instancetype)outputStreamToMemory;
+ (instancetype)outputStreamToBuffer:(uint8_t *)buffer capacity:(NSUInteger)capacity;
+ (instancetype)outputStreamToFileAtPath:(NSString *)path append:(BOOL)append;
+ (instancetype)outputStreamWithURL:(NSURL *)url append:(BOOL)append;
- (instancetype)initToMemory;
- (instancetype)initToBuffer:(uint8_t *)buffer capacity:(NSUInteger)capacity;
- (instancetype)initToFileAtPath:(NSString *)path append:(BOOL)append;
- (instancetype)initWithURL:(NSURL *)url append:(BOOL)append;
- (NSInteger)write:(const uint8_t *)buffer maxLength:(NSUInteger)length;
@property (readonly) BOOL hasSpaceAvailable;
@end
#endif
#endif
