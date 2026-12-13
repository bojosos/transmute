/* A private scratch directory, removed even when an I/O assertion fails. */
#import <Foundation/NSArray.h>
#import <Foundation/NSBundle.h>
#import <Foundation/NSData.h>
#import <Foundation/NSDictionary.h>
#import <Foundation/NSFileHandle.h>
#import <Foundation/NSFileManager.h>
#import <Foundation/NSProcessInfo.h>
#import <Foundation/NSPropertyList.h>
#import <Foundation/NSString.h>
#import <Foundation/NSURL.h>
#include <stdio.h>

static int exercise(NSFileManager *manager, NSURL *directory) {
    NSError *error = nil;
    NSURL *file = [NSURL fileURLWithPath:@"notes 1.txt" isDirectory:NO relativeToURL:directory];
    NSURLRelationship relationship = NSURLRelationshipOther;
    if (![file.path isEqualToString:[directory.path stringByAppendingPathComponent:@"notes 1.txt"]] ||
        ![manager getRelationship:&relationship ofDirectoryAtURL:directory toItemAtURL:file error:&error] ||
        relationship != NSURLRelationshipContains) return 3;

    NSString *text = @"line one\n\u03c0\n";
    NSData *utf8 = [text dataUsingEncoding:NSUTF8StringEncoding];
    if (![utf8 writeToURL:file options:NSDataWritingAtomic error:&error]) return 4;
    NSDictionary *properties = [file resourceValuesForKeys:@[NSURLPathKey, NSURLIsRegularFileKey, NSURLIsAliasFileKey]
                                                   error:&error];
    if (![properties[NSURLPathKey] isEqualToString:file.path] || ![properties[NSURLIsRegularFileKey] boolValue] ||
        !properties[NSURLIsAliasFileKey] || [properties[NSURLIsAliasFileKey] boolValue]) return 18;
    if ([[NSData data] writeToURL:file options:NSDataWritingWithoutOverwriting error:&error] ||
        ![error.domain isEqualToString:NSCocoaErrorDomain] || error.code != NSFileWriteFileExistsError) return 5;
    error = nil;
    NSString *read = [[NSString alloc] initWithContentsOfURL:file encoding:NSUTF8StringEncoding error:&error];
    if (![text isEqualToString:read]) return 6;

    NSString *hidden = [directory.path stringByAppendingPathComponent:@".hidden"];
    if (![manager createFileAtPath:hidden contents:utf8 attributes:nil]) return 7;
    NSArray<NSURL *> *contents = [manager contentsOfDirectoryAtURL:directory
        includingPropertiesForKeys:@[NSURLFileSizeKey] options:NSDirectoryEnumerationSkipsHiddenFiles error:&error];
    if (contents.count != 1 || ![contents.firstObject.path isEqualToString:file.path]) return 8;
    NSDictionary *metadata = [file resourceValuesForKeys:@[NSURLFileSizeKey, NSURLIsRegularFileKey] error:&error];
    if (![metadata[NSURLIsRegularFileKey] boolValue] || [metadata[NSURLFileSizeKey] unsignedIntegerValue] != utf8.length) return 9;
    NSDirectoryEnumerator<NSURL *> *entries = [manager enumeratorAtURL:directory includingPropertiesForKeys:nil
        options:NSDirectoryEnumerationSkipsHiddenFiles errorHandler:nil];
    NSURL *entry = entries.nextObject;
    if (![entry.path isEqualToString:file.path] || entries.level != 1 || entries.nextObject) return 10;
    NSDictionary *attributes = [manager attributesOfItemAtPath:entry.path error:&error];
    if (attributes.fileSize != utf8.length || ![attributes.fileType isEqualToString:NSFileTypeRegular]) return 11;
    NSDate *created = [NSDate dateWithTimeIntervalSinceReferenceDate:500000000.25];
    NSDate *modified = [NSDate dateWithTimeIntervalSinceReferenceDate:600000000.5];
    if (![manager setAttributes:@{NSFileModificationDate: modified} ofItemAtPath:entry.path error:&error] ||
        ![manager setAttributes:@{NSFileCreationDate: created} ofItemAtPath:entry.path error:&error]) return 19;
    attributes = [manager attributesOfItemAtPath:entry.path error:&error];
    if (attributes.fileCreationDate.timeIntervalSinceReferenceDate != 500000000.25 ||
        attributes.fileModificationDate.timeIntervalSinceReferenceDate != 600000000.5) return 20;
    NSError *missing = nil;
    if ([manager setAttributes:@{NSFileCreationDate: created}
            ofItemAtPath:[directory.path stringByAppendingPathComponent:@"missing"] error:&missing] ||
        ![missing.domain isEqualToString:NSCocoaErrorDomain]) return 21;

    NSFileHandle *handle = [NSFileHandle fileHandleForReadingFromURL:file error:&error];
    if (!handle) return 12;
    NSData *data = [handle readDataToEndOfFileAndReturnError:&error];
    if (![handle closeAndReturnError:&error] || ![data isEqualToData:utf8]) return 13;

    const unsigned char utf32[] = {0, 0, 0xfe, 0xff, 0, 0, 0x03, 0xc0, 0, 1, 0xf6, 0x80};
    NSData *encoded = [NSData dataWithBytes:utf32 length:sizeof(utf32)];
    if (![encoded writeToURL:file options:NSDataWritingAtomic error:&error]) return 22;
    NSStringEncoding detected = 0;
    NSString *decoded = [NSString stringWithContentsOfURL:file usedEncoding:&detected error:&error];
    if (![decoded isEqualToString:@"\u03c0\U0001f680"] || detected != NSUTF32StringEncoding) return 23;
    NSData *bigEndian = [decoded dataUsingEncoding:NSUTF32BigEndianStringEncoding allowLossyConversion:YES];
    if (![bigEndian isEqualToData:[NSData dataWithBytes:utf32 + 4 length:sizeof(utf32) - 4]]) return 24;
    if ([[[NSString alloc] initWithBytes:utf32 length:3 encoding:NSUTF32StringEncoding] autorelease]) return 25;
    return 0;
}

int main(void) {
    @autoreleasepool {
        NSFileManager *manager = [NSFileManager defaultManager];
        NSString *identifier = [NSProcessInfo processInfo].globallyUniqueString;
        if (!identifier.length || ![NSBundle mainBundle].bundlePath.length) return 1;
        NSURL *directory = [manager.temporaryDirectory URLByAppendingPathComponent:identifier isDirectory:YES];
        if (![manager createDirectoryAtURL:directory withIntermediateDirectories:NO attributes:nil error:NULL]) return 2;
        int status = exercise(manager, directory);
        if (![manager removeItemAtURL:directory error:NULL] || [manager fileExistsAtPath:directory.path]) return 14;
        if (status) return status;
        NSError *error = nil;
        NSData *bytes = [NSPropertyListSerialization dataWithPropertyList:@{@"id": identifier}
            format:NSPropertyListBinaryFormat_v1_0 options:0 error:&error];
        if (!bytes || error) return 15;
        NSPropertyListFormat format = 0;
        NSDictionary *decoded = [NSPropertyListSerialization propertyListWithData:bytes
            options:NSPropertyListImmutable format:&format error:&error];
        if (error || format != NSPropertyListBinaryFormat_v1_0 ||
            ![decoded[@"id"] isEqualToString:identifier]) return 16;
        NSData *broken = [NSData dataWithBytes:"bplist00" length:8];
        if ([NSPropertyListSerialization propertyListWithData:broken options:0 format:NULL error:&error] ||
            error.code != NSPropertyListReadCorruptError || ![error.domain isEqualToString:NSCocoaErrorDomain])
            return 17;
    }
    puts("SDK Foundation I/O passed");
    return 0;
}
