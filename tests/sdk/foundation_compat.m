#import <Foundation/Foundation.h>
#include <stdio.h>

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
        int status = round_trip(YES);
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
