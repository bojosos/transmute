#import <OSLog/OSLog.h>
#import <os/log.h>
#import <os/signpost.h>
#include <stdio.h>

// Swift's os_log overloads forward their CVarArg list through this same ABI.
static void with_args(os_log_t log, const char *format, ...) {
    va_list args;
    va_start(args, format);
    os_log_with_args(log, OS_LOG_TYPE_ERROR, format, args, &__dso_handle);
    va_end(args);
}

// Older clients still import this variadic entry point.
extern void _os_log_internal(void *, os_log_t, os_log_type_t, const char *, ...);

int main(void) {
    @autoreleasepool {
        os_log_t log = os_log_create("org.alchemy.sdk", "privacy");
        if (!log || !os_log_type_enabled(log, OS_LOG_TYPE_DEFAULT) ||
            os_log_type_enabled(OS_LOG_DISABLED, OS_LOG_TYPE_ERROR)) return 1;
        os_log_t retained = os_retain(log);
        if (retained != log) return 24;
        os_release(retained);
        int called = 0;
        os_log_error(OS_LOG_DISABLED, "ignored %d", ++called);
        _os_log_internal(&__dso_handle, OS_LOG_DISABLED, OS_LOG_TYPE_FAULT, "ignored");
        if (os_signpost_enabled(log)) return 2;
        os_signpost_event_emit(log, OS_SIGNPOST_ID_EXCLUSIVE, "disabled", "%d", ++called);
        if (called) return 3;

        int sequence = 41;
        os_log(log, "packed %{public}s %{private}s %{sensitive}d %d 100%%",
               "hello", "hidden-c-string", 999, ++sequence);
        if (sequence != 42) return 21;
        os_log_error(log, "object %@ %{public}@ %{private}@ %u",
                     @"hidden-default", @"visible", @"hidden-object", 44u);
        with_args(log, "list %{private}d %{public}s %@ %{public}@ %*.*f %d",
                  777, "record", @"hidden-list", @"visible", 5, 2, 1.25, -5);
        _os_log_internal(&__dso_handle, log, OS_LOG_TYPE_DEFAULT,
                         "internal %s %{private}lld %{public}.*s %u", "hidden-old", 888LL, 2, "yes", 6u);
        os_log_fault(log, "range %{public}.3s %{private}.*s %{public}.*s %lld",
                     "abcdef", 2, "hidden-range", 4, "test!", -9LL);
        os_log(OS_LOG_DEFAULT, "constant");
        os_release(log);

        NSError *error = nil;
        OSLogStore *store = [OSLogStore storeWithScope:OSLogStoreCurrentProcessIdentifier error:&error];
        if (!store || error) return 4;
        OSLogEnumerator *entries = [store entriesEnumeratorAndReturnError:&error];
        if (!entries || error) return 5;
        if (![entries isKindOfClass:NSClassFromString(@"OSLogEnumerator")]) return 22;
        NSString *messages[] = {
            @"packed hello <private> <private> 42 100%",
            @"object <private> visible <private> 44",
            @"list <private> record <private> visible  1.25 -5",
            @"internal <private> <private> ye 6",
            @"range abc <private> test -9",
            @"constant"
        };
        OSLogEntryLogLevel levels[] = {
            OSLogEntryLogLevelNotice, OSLogEntryLogLevelError, OSLogEntryLogLevelError,
            OSLogEntryLogLevelNotice, OSLogEntryLogLevelFault, OSLogEntryLogLevelNotice
        };
        for (int i = 0; i < 6; ++i) {
            OSLogEntryLog *entry = (OSLogEntryLog *)[entries nextObject];
            if (![entry isKindOfClass:[OSLogEntryLog class]] || entry.level != levels[i]) return 6 + i;
            if (![entry.composedMessage isEqualToString:messages[i]]) return 12 + i;
            if (i < 5 && (![entry.subsystem isEqualToString:@"org.alchemy.sdk"] ||
                          ![entry.category isEqualToString:@"privacy"])) return 18;
            if (!i && ![entry.formatString isEqualToString:@"packed %{public}s %{private}s %{sensitive}d %d 100%%"])
                return 19;
        }
        if ([entries nextObject]) return 20;
        OSLogEnumerator *reverse = [store entriesEnumeratorWithOptions:OSLogEnumeratorReverse
                                                              position:nil predicate:nil error:&error];
        if (error || ![[[reverse nextObject] composedMessage] isEqualToString:@"constant"]) return 23;
        puts("SDK oslog passed");
    }
    return 0;
}
