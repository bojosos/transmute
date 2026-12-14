#import <Foundation/Foundation.h>
#include <stdio.h>

static int relative_urls(void) {
    // Keep only the relative URL alive across an autorelease pool boundary.
    NSURL *relative;
    @autoreleasepool {
        NSURL *base = [NSURL URLWithString:@"https://example.invalid:8443/books/vol1/"];
        NSURLComponents *source = [NSURLComponents componentsWithString:@"../red%20book?view=1#notes"];
        relative = [[source URLRelativeToURL:base] retain];
    }
    if (![relative.relativeString isEqualToString:@"../red%20book?view=1#notes"] ||
        ![relative.baseURL.absoluteString isEqualToString:@"https://example.invalid:8443/books/vol1/"]) return 12;
    NSURL *absolute = relative.absoluteURL;
    if (![absolute.absoluteString isEqualToString:@"https://example.invalid:8443/books/red%20book?view=1#notes"] ||
        ![relative.absoluteString isEqualToString:absolute.relativeString] || absolute.baseURL ||
        ![relative.path isEqualToString:@"/books/red book"] ||
        ![relative.relativePath isEqualToString:@"../red%20book"] || [relative isEqual:absolute]) return 13;
    NSURLComponents *local = [NSURLComponents componentsWithURL:relative resolvingAgainstBaseURL:NO];
    NSURLComponents *full = [NSURLComponents componentsWithURL:relative resolvingAgainstBaseURL:YES];
    if (local.host || ![local.path isEqualToString:@"../red book"] ||
        ![full.host isEqualToString:@"example.invalid"] || ![full.path isEqualToString:@"/books/red book"] ||
        ![local.string isEqualToString:relative.relativeString]) return 14;
    NSURL *nested = [NSURL URLWithString:@"#other" relativeToURL:relative];
    NSURL *independent = [NSURL URLWithString:@"https://other.invalid/new" relativeToURL:relative];
    NSURL *append = [relative URLByAppendingPathComponent:@"page 1"];
    if (![append.relativeString isEqualToString:@"../red%20book/page%201?view=1#notes"] ||
        ![append.baseURL isEqual:relative.baseURL]) return 16;
    NSURL *mirror = [NSURL URLWithString:@"//cdn.invalid/v1" relativeToURL:relative];
    if (![mirror.relativeString isEqualToString:@"//cdn.invalid/v1"] ||
        ![mirror.absoluteString isEqualToString:@"https://cdn.invalid/v1"] || mirror.port) return 25;
    NSURL *traversal = [NSURL URLWithString:@"../.././v2//items/../." relativeToURL:relative];
    if (![traversal.absoluteString isEqualToString:@"https://example.invalid:8443/v2//"] ||
        ![traversal.relativeString isEqualToString:@"../.././v2//items/../."]) return 30;
    NSURL *restored = [NSURL URLWithDataRepresentation:relative.dataRepresentation relativeToURL:relative.baseURL];
    if (![restored isEqual:relative] || restored.hash != relative.hash ||
        ![[NSURL absoluteURLWithDataRepresentation:relative.dataRepresentation
                                    relativeToURL:relative.baseURL] isEqual:absolute]) return 26;
    [relative release];
    if (![nested.relativeString isEqualToString:@"#other"] ||
        ![nested.absoluteString isEqualToString:@"https://example.invalid:8443/books/red%20book?view=1#other"] ||
        nested.baseURL.baseURL || ![nested.baseURL.absoluteString isEqualToString:absolute.absoluteString] ||
        independent.baseURL || ![independent.host isEqualToString:@"other.invalid"]) return 15;
    return 0;
}

static int query_items(void) {
    NSURLComponents *parts = [NSURLComponents componentsWithString:@"items"];
    if (parts.queryItems || parts.percentEncodedQueryItems) return 17;
    parts.queryItems = @[];
    if (![parts.string isEqualToString:@"items?"] || !parts.queryItems || parts.queryItems.count ||
        !parts.percentEncodedQueryItems || parts.percentEncodedQueryItems.count) return 18;
    parts.percentEncodedQuery = @"&empty=&tag=one&flag&tag=A%2BB%3DC&";
    NSArray<NSURLQueryItem *> *items = parts.queryItems;
    if (items.count != 6 || ![items[0].name isEqualToString:@""] || items[0].value ||
        ![items[1].value isEqualToString:@""] || items[3].value || ![items[4].name isEqualToString:@"tag"] ||
        ![items[4].value isEqualToString:@"A+B=C"] || ![items[5].name isEqualToString:@""]) return 19;
    parts.queryItems = @[[NSURLQueryItem queryItemWithName:@"tag+&=" value:@"C++ = &"]];
    if (![parts.percentEncodedQuery isEqualToString:@"tag+%26%3D=C++%20%3D%20%26"] ||
        ![parts.queryItems[0].value isEqualToString:@"C++ = &"]) return 20;
    parts.percentEncodedQueryItems = @[[NSURLQueryItem queryItemWithName:@"q%3D" value:@"A%2BB%26C"]];
    if (![parts.string isEqualToString:@"items?q%3D=A%2BB%26C"] ||
        ![parts.queryItems[0].name isEqualToString:@"q="] || ![parts.queryItems[0].value isEqualToString:@"A+B&C"]) return 21;
    parts.queryItems = nil;
    if (![parts.string isEqualToString:@"items"] || parts.query) return 22;
    return 0;
}

static int encoded_urls(void) {
    NSString *source = @"https://example.invalid/a b%2Fc?query=50%#a#b";
    NSString *encoded = @"https://example.invalid/a%20b%2Fc?query=50%25#a%23b";
    if ([NSURL URLWithString:@"bad%2z" encodingInvalidCharacters:NO] ||
        [NSURLComponents componentsWithString:source encodingInvalidCharacters:NO] ||
        [[NSURL alloc] initWithString:source encodingInvalidCharacters:NO] ||
        [[NSURLComponents alloc] initWithString:@"bad%2z" encodingInvalidCharacters:NO]) return 23;
    NSURL *url = [[NSURL alloc] initWithString:source encodingInvalidCharacters:YES];
    NSURLComponents *parts = [[NSURLComponents alloc] initWithString:source encodingInvalidCharacters:YES];
    if (![url.absoluteString isEqualToString:encoded] || ![parts.string isEqualToString:encoded] ||
        ![[NSURL URLWithString:encoded encodingInvalidCharacters:NO].absoluteString isEqualToString:encoded] ||
        ![[NSURLComponents componentsWithString:source encodingInvalidCharacters:YES].URL isEqual:url]) return 24;
    [url release];
    [parts release];
    NSURLComponents *reference = [NSURLComponents new];
    reference.path = @"a:b/c:d";
    if (![reference.string isEqualToString:@"a%3Ab/c:d"] || reference.URL.scheme ||
        ![reference.URL.path isEqualToString:reference.path]) return 27;
    [reference release];
    NSString *original = @"HtTpS://example.invalid:00443/path;param?#";
    NSURLComponents *roundTrip = [NSURLComponents componentsWithString:original encodingInvalidCharacters:NO];
    if (![roundTrip.string isEqualToString:original] || ![roundTrip.URL.relativeString isEqualToString:original] ||
        roundTrip.port.integerValue != 443 || ![roundTrip.fragment isEqualToString:@""]) return 28;
    if ([NSURLComponents componentsWithString:@"https://host:12:34/" encodingInvalidCharacters:NO] ||
        [NSURL URLWithString:@"https://ho]st/" encodingInvalidCharacters:NO]) return 29;
    return 0;
}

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
        int status = relative_urls();
        if (status) return status;
        status = query_items();
        if (status) return status;
        status = encoded_urls();
        if (status) return status;
        [text release];
    }
    puts("SDK text pipeline passed");
    return 0;
}
