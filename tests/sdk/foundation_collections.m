/* Exercise callbacks and container lifetimes through the guest Objective-C ABI. */
#import <Foundation/NSArray.h>
#import <Foundation/NSDictionary.h>
#import <Foundation/NSIndexSet.h>
#import <Foundation/NSOrderedSet.h>
#import <Foundation/NSSortDescriptor.h>
#import <Foundation/NSString.h>
#include <stdio.h>

static int sorted_search(void) {
    NSMutableArray<NSNumber *> *values = [NSMutableArray arrayWithCapacity:256];
    for (NSUInteger i = 0; i < 256; ++i) [values addObject:@3];
    __block NSUInteger comparisons = 0;
    NSComparator compare = ^NSComparisonResult(id left, id right) {
        ++comparisons;
        return [left compare:right];
    };
    NSRange range = NSMakeRange(4, 240);
    NSUInteger last = [values indexOfObject:@3 inSortedRange:range options:NSBinarySearchingLastEqual usingComparator:compare];
    if (last != 243 || comparisons > 12) return 1;
    NSUInteger after = [values indexOfObject:@3 inSortedRange:range
        options:NSBinarySearchingLastEqual | NSBinarySearchingInsertionIndex usingComparator:compare];
    if (after != 244 || comparisons > 24) return 2;
    if ([values indexOfObject:@2 inSortedRange:range options:0 usingComparator:compare] != NSNotFound ||
        [values indexOfObject:@2 inSortedRange:NSMakeRange(17, 0)
            options:NSBinarySearchingInsertionIndex usingComparator:compare] != 17) return 3;
    return 0;
}

static int collection_edits(void) {
    NSArray *rows = @[@{@"rank": @2, @"name": @"a"}, @{@"rank": @1, @"name": @"b"}, @{@"rank": @2, @"name": @"c"}];
    NSSortDescriptor *rank = [NSSortDescriptor sortDescriptorWithKey:@"rank" ascending:YES];
    NSArray<NSDictionary *> *ordered = [rows sortedArrayUsingDescriptors:@[rank]];
    if (![ordered[0][@"name"] isEqual:@"b"] || ![ordered[1][@"name"] isEqual:@"a"] ||
        ![ordered[2][@"name"] isEqual:@"c"]) return 4;
    NSMutableOrderedSet *unique = [NSMutableOrderedSet orderedSetWithArray:@[@3, @2, @3, @1]];
    [unique sortWithOptions:NSSortStable usingComparator:^NSComparisonResult(id a, id b) { return [a compare:b]; }];
    if (![unique.array isEqualToArray:@[@1, @2, @3]]) return 5;

    NSMutableArray<NSNumber *> *values = [NSMutableArray arrayWithArray:@[@1, @3, @5]];
    NSMutableIndexSet *positions = [NSMutableIndexSet indexSetWithIndex:1];
    [positions addIndex:3];
    [values insertObjects:@[@2, @4] atIndexes:positions];
    NSIndexSet *even = [values indexesOfObjectsPassingTest:^BOOL(NSNumber *number, NSUInteger index, BOOL *stop) {
        (void)index; (void)stop;
        return number.integerValue % 2 == 0;
    }];
    if (![even isEqualToIndexSet:positions]) return 6;
    __block NSUInteger visited = 0;
    [values enumerateObjectsAtIndexes:even options:NSEnumerationReverse usingBlock:^(NSNumber *value, NSUInteger i, BOOL *stop) {
        visited += i * value.unsignedIntegerValue;
        *stop = YES;
    }];
    if (visited != 12) return 7;
    [values removeObjectsAtIndexes:even];
    if (![values isEqualToArray:@[@1, @3, @5]]) return 8;

    NSMutableArray *owners = [NSMutableArray array];
    @autoreleasepool {
        [owners addObject:[NSMutableString stringWithString:@"unique"]];
    }
    [owners replaceObjectsInRange:NSMakeRange(0, 1) withObjectsFromArray:owners];
    if (![owners.firstObject isEqualToString:@"unique"]) return 9;
    [values replaceObjectsInRange:NSMakeRange(0, 1) withObjectsFromArray:values range:NSMakeRange(1, 2)];
    if (![values isEqualToArray:@[@3, @5, @3, @5]]) return 10;

    NSCountedSet<NSNumber *> *bag = [[NSCountedSet alloc] initWithArray:values];
    [bag removeObject:@3];
    if (bag.count != 2 || [bag countForObject:@3] != 1 || [bag countForObject:@5] != 2) return 11;
    NSMutableDictionary *counts = [NSMutableDictionary dictionary];
    [counts setDictionary:@{@"three": @([bag countForObject:@3]), @"five": @([bag countForObject:@5])}];
    [counts setDictionary:counts];
    NSArray *keys = [counts keysSortedByValueUsingComparator:^NSComparisonResult(id a, id b) { return [a compare:b]; }];
    if (![keys isEqualToArray:@[@"three", @"five"]]) return 12;
    return 0;
}

static int dictionary_keys(void) {
    NSMutableDictionary *d = [NSMutableDictionary dictionary];
    for (int i = 0; i < 64; ++i) d[@(i)] = @(i + 300);
    if ([d[@42.0] intValue] != 342 || [d[@(-0.0)] intValue] != 300) return 17;
    // Both round to the same double but represent distinct integer keys.
    d[@9007199254740992LL] = @1;
    d[@9007199254740993LL] = @2;
    if ([d[@9007199254740992LL] intValue] != 1 || [d[@9007199254740993LL] intValue] != 2) return 18;
    d[@42.0] = @77;
    if ([d[@42] intValue] != 77 || d.count != 66) return 19;
    [d removeObjectForKey:@0];
    if (d[@0] || [d[@1] intValue] != 301 || [d[@63] intValue] != 363) return 20;
    for (int i = 0; i < 32; ++i) d[[NSString stringWithFormat:@"key-%d", i]] = @(1000 + i);
    [d removeObjectForKey:@"key-10"];
    if (d[@"key-10"] || [d[@"key-11"] intValue] != 1011) return 21;
    NSDictionary *copy = [d copy];
    [d removeAllObjects];
    for (int i = 0; i < 32; ++i) d[@(i)] = @(i);
    if (d.count != 32 || d[@42] || d[@"key-11"] || [d[@30] intValue] != 30 ||
        [copy[@42] intValue] != 77 || [copy[@"key-11"] intValue] != 1011) return 22;
    [copy release];
    return 0;
}

static int string_edits(void) {
    NSMutableString *s = [NSMutableString stringWithString:@"xAaA!"];
    NSUInteger count = [s replaceOccurrencesOfString:@"aa" withString:@"b"
        options:NSBackwardsSearch | NSCaseInsensitiveSearch range:NSMakeRange(1, 3)];
    if (count != 1 || ![s isEqualToString:@"xAb!"]) return 13;
    count = [s replaceOccurrencesOfString:@"([A-Z])" withString:@"<$1>"
        options:NSRegularExpressionSearch range:NSMakeRange(0, s.length)];
    if (count != 1 || ![s isEqualToString:@"x<A>b!"]) return 14;
    if ([s replaceOccurrencesOfString:@"" withString:@"x" options:0 range:NSMakeRange(0, s.length)] ||
        ![s isEqualToString:@"x<A>b!"]) return 15;
    NSString *lines = @"one\r\ntwo";
    __block NSUInteger covered = 0;
    [lines enumerateSubstringsInRange:NSMakeRange(0, lines.length) options:NSStringEnumerationByLines
        usingBlock:^(NSString *line, NSRange range, NSRange enclosing, BOOL *stop) {
            if ([line isEqualToString:@"one"] && range.length == 3) covered = enclosing.length;
            *stop = YES;
        }];
    if (covered != 5) return 16;
    return 0;
}

int main(void) {
    @autoreleasepool {
        int status = sorted_search();
        if (!status) status = collection_edits();
        if (!status) status = dictionary_keys();
        if (!status) status = string_edits();
        if (status) return status;
    }
    puts("SDK Foundation collections passed");
    return 0;
}
