#import <Foundation/Foundation.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        // Clang can lower empty literals to the immutable collection singleton exports.
        NSArray *empty = @[];
        NSDictionary *emptyMap = @{};
        if (!empty || !emptyMap || empty.count || emptyMap.count) return 11;
        const char source[] = " 23: Red, blue, Red";
        NSInputStream *input = [NSInputStream inputStreamWithData:[NSData dataWithBytes:source length:sizeof source - 1]];
        NSOutputStream *output = [NSOutputStream outputStreamToMemory];
        [input open];
        [output open];
        if (!input.hasBytesAvailable || !output.hasSpaceAvailable) return 1;
        uint8_t chunk[5];
        NSInteger n;
        while ((n = [input read:chunk maxLength:sizeof chunk]) > 0) {
            if ([output write:chunk maxLength:n] != n) return 2;
        }
        if (n != 0 || input.streamStatus != NSStreamStatusAtEnd) return 3;
        NSData *bytes = [output propertyForKey:NSStreamDataWrittenToMemoryStreamKey];
        NSString *text = [[NSString alloc] initWithData:bytes encoding:NSUTF8StringEncoding];
        [input close];
        [output close];

        NSScanner *scanner = [NSScanner scannerWithString:text];
        NSInteger number = 0;
        if (![scanner scanInteger:&number] || number != 23 || ![scanner scanString:@":" intoString:NULL]) return 4;
        NSUInteger location = scanner.scanLocation;
        if ([scanner scanInteger:&number] || scanner.scanLocation != location) return 5;
        NSString *items = [text substringFromIndex:location];
        NSRange range = NSMakeRange(0, items.length);
        NSError *error = nil;
        NSRegularExpression *regex = [NSRegularExpression regularExpressionWithPattern:@"(?<word>[a-z]+)"
            options:NSRegularExpressionCaseInsensitive error:&error];
        NSTextCheckingResult *first = [regex firstMatchInString:items options:0 range:range];
        if (!first || error || first.numberOfRanges != 2 || first.resultType != NSTextCheckingTypeRegularExpression ||
            ![[items substringWithRange:[first rangeWithName:@"word"]] isEqualToString:@"Red"]) return 6;
        NSMutableArray *words = [NSMutableArray array];
        [regex enumerateMatchesInString:items options:0 range:range usingBlock:^(NSTextCheckingResult *match, NSMatchingFlags flags, BOOL *stop) {
            [words addObject:[items substringWithRange:match.range]];
        }];
        if (words.count != 3 || [NSRegularExpression regularExpressionWithPattern:@"(" options:0 error:&error] || !error) return 7;
        NSPredicate *red = [NSPredicate predicateWithFormat:@"SELF ==[c] %@", @"red"];
        NSCompoundPredicate *other = [NSCompoundPredicate notPredicateWithSubpredicate:red];
        NSArray *filtered = [words filteredArrayUsingPredicate:other];
        if (filtered.count != 1 || ![filtered[0] isEqualToString:@"blue"] || ![red evaluateWithObject:@"RED"]) return 8;

        NSURLComponents *url = [NSURLComponents componentsWithString:@"https://example.invalid/items"];
        url.path = @"/red blue";
        url.queryItems = @[[NSURLQueryItem queryItemWithName:@"tag" value:@"A&B"], [NSURLQueryItem queryItemWithName:@"flag" value:nil]];
        if (![url.percentEncodedPath isEqualToString:@"/red%20blue"] ||
            ![[url.string substringWithRange:url.rangeOfQuery] isEqualToString:@"tag=A%26B&flag"]) return 9;
        NSURLComponents *decoded = [NSURLComponents componentsWithURL:url.URL resolvingAgainstBaseURL:NO];
        if (![decoded.queryItems[0].value isEqualToString:@"A&B"] || decoded.queryItems[1].value) return 10;
        [text release];
    }
    puts("SDK text pipeline passed");
    return 0;
}
