#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <mach-o/dyld_priv.h>
#include <objc/objc-gdb.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>

static int current_major(void) API_AVAILABLE(ios(17.0), macos(14.0));
static int current_major(void) {
    return (int)[[NSProcessInfo processInfo] operatingSystemVersion].majorVersion;
}

static int provider_version(void) {
    const void *data = &objc_debug_realized_class_generation_count;
    const struct mach_header *header = dyld_image_header_containing_address(data);
    if (!header || header == _dyld_get_image_header(0) ||
        dyld_image_header_containing_address(&objc_debug_class_rw_data_mask) != header ||
        dyld_image_header_containing_address((const void *)&objc_getClass) != header) return 24;
    Dl_info info;
    if (!dladdr(data, &info) || info.dli_fbase != header || info.dli_saddr != data ||
        !info.dli_fname || strcmp(info.dli_fname, "/usr/lib/libobjc.A.dylib") ||
        !info.dli_sname || strcmp(info.dli_sname, "objc_debug_realized_class_generation_count")) return 25;
    uuid_t uuid;
    if (_dyld_get_image_uuid(header, uuid)) return 26;
    NSOperatingSystemVersion os = [[NSProcessInfo processInfo] operatingSystemVersion];
    if (@available(macOS 14.0, *)) {
        if (current_major() != 14) return 29;
    } else return 30;
    if (__builtin_available(macOS 14.0.1, *)) return 31;
    if (@available(macOS 15.0, *)) return 32;
    const uint32_t version = (uint32_t)(os.majorVersion << 16 | os.minorVersion << 8 | os.patchVersion);
    __block unsigned calls = 0;
    void (^unexpected)(dyld_platform_t, uint32_t, uint32_t) = ^(dyld_platform_t p, uint32_t s, uint32_t v) {
        (void)p; (void)s; (void)v;
        ++calls;
    };
    // Neither an exported data pointer nor an interior address is a header.
    dyld_get_image_versions((const struct mach_header *)data, unexpected);
    dyld_get_image_versions((const struct mach_header *)info.dli_fname, unexpected);
    if (calls) return 28;
    dyld_get_image_versions(header, ^(dyld_platform_t platform, uint32_t sdk, uint32_t minimum) {
        if (platform == dyld_get_active_platform() && sdk == 0 && minimum == version) ++calls;
    });
    return version && calls == 1 ? 0 : 27;
}

// Exercise the public stream callbacks, including short transfers that split
// a multibyte string, and a transport error after an otherwise valid document.
@interface ShortOutput : NSOutputStream
@end
@implementation ShortOutput
- (NSInteger)write:(const uint8_t *)buffer maxLength:(NSUInteger)length {
    return [super write:buffer maxLength:length > 3 ? 3 : length];
}
@end

@interface ShortInput : NSInputStream
@end
@implementation ShortInput
- (NSInteger)read:(uint8_t *)buffer maxLength:(NSUInteger)length {
    return [super read:buffer maxLength:length > 1 ? 1 : length];
}
@end

@interface FailingInput : NSInputStream
@end
@implementation FailingInput
- (NSInteger)read:(uint8_t *)buffer maxLength:(NSUInteger)length {
    NSInteger count = [super read:buffer maxLength:length];
    return count == 0 ? -1 : count;
}
- (NSError *)streamError {
    return [NSError errorWithDomain:@"test.transport" code:27 userInfo:nil];
}
@end

static int round_trip(BOOL json) {
    NSError *error = nil;
    NSDictionary *document = @{@"title": @"café/menu", @"values": @[@42, @-7]};
    NSOutputStream *output = [ShortOutput outputStreamToMemory];
    [output open];
    NSInteger count = json
        ? [NSJSONSerialization writeJSONObject:document toStream:output
            options:NSJSONWritingSortedKeys | NSJSONWritingWithoutEscapingSlashes error:&error]
        : [NSPropertyListSerialization writePropertyList:document toStream:output
            format:NSPropertyListBinaryFormat_v1_0 options:0 error:&error];
    NSData *encoded = [output propertyForKey:NSStreamDataWrittenToMemoryStreamKey];
    if (error || count <= 3 || (NSUInteger)count != encoded.length || output.streamStatus != NSStreamStatusOpen) return 1;
    [output close];
    if (json) {
        NSData *expected = [@"{\"title\":\"café/menu\",\"values\":[42,-7]}" dataUsingEncoding:NSUTF8StringEncoding];
        if (![encoded isEqualToData:expected]) return 2;
    }

    NSInputStream *input = [ShortInput inputStreamWithData:encoded];
    [input open];
    NSPropertyListFormat format = 0;
    NSDictionary *decoded = json
        ? [NSJSONSerialization JSONObjectWithStream:input options:NSJSONReadingMutableContainers error:&error]
        : [NSPropertyListSerialization propertyListWithStream:input options:NSPropertyListMutableContainers
            format:&format error:&error];
    if (error || input.streamStatus != NSStreamStatusAtEnd || ![decoded isKindOfClass:[NSMutableDictionary class]]) return 3;
    if (![decoded[@"title"] isEqualToString:document[@"title"]] || [decoded[@"values"][1] intValue] != -7) return 4;
    if (!json && format != NSPropertyListBinaryFormat_v1_0) return 5;
    [input close];

    input = [FailingInput inputStreamWithData:encoded];
    [input open];
    id result = json
        ? [NSJSONSerialization JSONObjectWithStream:input options:0 error:&error]
        : [NSPropertyListSerialization propertyListWithStream:input options:0 format:NULL error:&error];
    if (result || error.code != 27 || ![error.domain isEqualToString:@"test.transport"]) return 6;
    [input close];

    uint8_t storage[4];
    output = [NSOutputStream outputStreamToBuffer:storage capacity:sizeof storage];
    [output open];
    error = nil;
    count = json
        ? [NSJSONSerialization writeJSONObject:document toStream:output options:0 error:&error]
        : [NSPropertyListSerialization writePropertyList:document toStream:output
            format:NSPropertyListXMLFormat_v1_0 options:0 error:&error];
    if (count != 0 || !error || (!json && error.code != NSPropertyListWriteStreamError)) return 7;
    [output close];
    return 0;
}

int main(void) {
    @autoreleasepool {
        int status = provider_version();
        if (status) return status;
        status = round_trip(YES);
        if (status) return status;
        status = round_trip(NO);
        if (status) return 10 + status;

        if (![NSJSONSerialization isValidJSONObject:@[@1.25]] ||
            [NSJSONSerialization isValidJSONObject:@[@{@"bad": @(__builtin_nan(""))}]] ||
            [NSJSONSerialization isValidJSONObject:@[@(__builtin_inf())]]) return 21;
        NSError *error = nil;
        NSInputStream *input = [NSInputStream inputStreamWithData:[@"42" dataUsingEncoding:NSUTF8StringEncoding]];
        [input open];
        NSNumber *fragment = [NSJSONSerialization JSONObjectWithStream:input options:NSJSONReadingFragmentsAllowed error:&error];
        if (error || fragment.intValue != 42) return 22;
        [input close];
        input = [NSInputStream inputStreamWithData:[@"[}" dataUsingEncoding:NSUTF8StringEncoding]];
        [input open];
        if ([NSJSONSerialization JSONObjectWithStream:input options:0 error:&error] ||
            error.code != 3840 || ![error.domain isEqualToString:NSCocoaErrorDomain]) return 23;
        [input close];
    }
    puts("SDK Foundation compatibility passed");
    return 0;
}
