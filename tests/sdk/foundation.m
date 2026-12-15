#import <Foundation/Foundation.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

@interface Counter : NSObject {
    @public NSUInteger total;
}
- (void)record:(NSNotification *)note;
@end
@implementation Counter
- (void)record:(NSNotification *)note {
    NSNumber *amount = note.userInfo[@"amount"];
    total += amount.unsignedIntegerValue;
}
@end

static int log_matches(FILE *stream, const char *expected) {
    char bytes[96];
    if (fseek(stream, 0, SEEK_SET)) return 0;
    size_t count = fread(bytes, 1, sizeof bytes, stream);
    return feof(stream) && !ferror(stream) && count == strlen(expected) && !memcmp(bytes, expected, count);
}

static int check_log_stderr(void) {
    int saved = dup(STDERR_FILENO);
    if (saved < 0) return 0;
    FILE *outer = tmpfile(), *inner = tmpfile();
    int ok = 0;
    if (!outer || !inner || dup2(fileno(outer), STDERR_FILENO) != STDERR_FILENO) goto restore;
    NSLog(@"SDK-log-before");
    if (dup2(fileno(inner), STDERR_FILENO) != STDERR_FILENO) goto restore;
    NSLog(@"SDK-log-capture-%d", 42);
    if (close(STDERR_FILENO)) goto restore;
    // A closed descriptor must neither reuse the previous file nor fall
    // through to the host. The runner also checks for the SDK-log- prefix.
    NSLog(@"SDK-log-closed");
    if (dup2(fileno(outer), STDERR_FILENO) != STDERR_FILENO) goto restore;
    NSLog(@"SDK-log-restored");
    ok = 1;
restore:
    if (dup2(saved, STDERR_FILENO) != STDERR_FILENO) ok = 0;
    if (close(saved)) ok = 0;
    if (ok) ok = log_matches(outer, "SDK-log-before\nSDK-log-restored\n") &&
                 log_matches(inner, "SDK-log-capture-42\n");
    if (outer && fclose(outer)) ok = 0;
    if (inner && fclose(inner)) ok = 0;
    return ok;
}

int main(void) {
    @autoreleasepool {
        NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:@"results.json"];
        NSURL *url = [NSURL fileURLWithPath:path];
        if (!url.isFileURL || ![url.lastPathComponent isEqualToString:@"results.json"]) return 1;
        NSRange suffix = [path rangeOfString:@".json"];
        if (suffix.location == NSNotFound || NSMaxRange(suffix) != path.length ||
            ![[path substringWithRange:suffix] isEqualToString:@".json"]) return 2;
        NSValue *boxed = [NSValue valueWithRect:NSMakeRect(-1, 2, 8, 6)];
        if (!NSEqualRects(NSInsetRect(boxed.rectValue, 0.5, 1), NSMakeRect(-0.5, 3, 7, 4))) return 3;

        NSMutableArray<NSString *> *keys = [NSMutableArray arrayWithObject:@"failed"];
        [keys addObject:@"passed"];
        keys[0] = @"skipped";
        NSMutableDictionary<NSString *, NSNumber *> *counts = [NSMutableDictionary dictionary];
        counts[keys[0]] = @2;
        counts[keys[1]] = @(40UL);
        NSError *error = nil;
        NSData *data = [NSJSONSerialization dataWithJSONObject:counts options:NSJSONWritingSortedKeys error:&error];
        if (!data || error) return 4;
        NSDictionary<NSString *, NSNumber *> *decoded =
            [NSJSONSerialization JSONObjectWithData:data options:0 error:&error];
        if (error || decoded.count != 2 || decoded[@"passed"].integerValue != 40) return 5;

        Counter *counter = [[Counter alloc] init];
        NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
        [center addObserver:counter selector:@selector(record:) name:@"Count" object:nil];
        for (NSString *key in keys) {
            [center postNotificationName:@"Count" object:nil userInfo:@{@"amount": decoded[key]}];
        }
        [center removeObserver:counter];
        [center postNotificationName:@"Count" object:nil userInfo:@{@"amount": @1}];
        if (counter->total != 42) return 6;

        NSData *invalid = [@"[}" dataUsingEncoding:NSUTF8StringEncoding];
        if ([NSJSONSerialization JSONObjectWithData:invalid options:0 error:&error] || !error ||
            !error.localizedDescription.length) return 7;
        if (!check_log_stderr()) return 8;
        puts("SDK foundation passed");
    }
    return 0;
}
