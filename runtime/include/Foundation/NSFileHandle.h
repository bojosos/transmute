#ifndef ALCHEMY_NSFILEHANDLE_H
#define ALCHEMY_NSFILEHANDLE_H
#include "Foundation.h"
#ifdef __OBJC__
@interface NSFileHandle : NSObject
+ (NSFileHandle *)fileHandleWithStandardInput;
+ (NSFileHandle *)fileHandleWithStandardOutput;
+ (NSFileHandle *)fileHandleWithStandardError;
+ (NSFileHandle *)fileHandleWithNullDevice;
+ (instancetype)fileHandleForReadingAtPath:(NSString *)path;
+ (instancetype)fileHandleForWritingAtPath:(NSString *)path;
+ (instancetype)fileHandleForUpdatingAtPath:(NSString *)path;
+ (instancetype)fileHandleForReadingFromURL:(NSURL *)url error:(NSError **)error;
+ (instancetype)fileHandleForWritingToURL:(NSURL *)url error:(NSError **)error;
+ (instancetype)fileHandleForUpdatingURL:(NSURL *)url error:(NSError **)error;
- (instancetype)initWithFileDescriptor:(int)descriptor;
- (instancetype)initWithFileDescriptor:(int)descriptor closeOnDealloc:(BOOL)close;
- (int)fileDescriptor;
- (NSData *)availableData;
- (NSData *)readDataOfLength:(NSUInteger)length;
- (NSData *)readDataUpToLength:(NSUInteger)length error:(NSError **)error;
- (NSData *)readDataToEndOfFile;
- (NSData *)readDataToEndOfFileAndReturnError:(NSError **)error;
- (void)writeData:(NSData *)data;
- (BOOL)writeData:(NSData *)data error:(NSError **)error;
- (unsigned long long)offsetInFile;
- (BOOL)getOffset:(unsigned long long *)offset error:(NSError **)error;
- (void)seekToFileOffset:(unsigned long long)offset;
- (BOOL)seekToOffset:(unsigned long long)offset error:(NSError **)error;
- (unsigned long long)seekToEndOfFile;
- (BOOL)seekToEndReturningOffset:(unsigned long long *)offset error:(NSError **)error;
- (void)truncateFileAtOffset:(unsigned long long)offset;
- (BOOL)truncateAtOffset:(unsigned long long)offset error:(NSError **)error;
- (void)synchronizeFile;
- (BOOL)synchronizeAndReturnError:(NSError **)error;
- (void)closeFile;
- (BOOL)closeAndReturnError:(NSError **)error;
@end
@interface NSPipe : NSObject
+ (NSPipe *)pipe;
- (NSFileHandle *)fileHandleForReading;
- (NSFileHandle *)fileHandleForWriting;
@end
#endif
#endif
