#include <CoreFoundation/CFString.h>
#include <CoreFoundation/CFURL.h>
#include <CoreFoundation/CFLocale.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(CFComparisonResult) == sizeof(CFIndex), "comparison return width");
_Static_assert(sizeof(CFURLPathStyle) == 8 && sizeof(CFRange) == 16, "LP64 URL types");

static int matches(CFStringRef owned, CFStringRef expected) {
    if (!owned) return 0;
    int equal = CFEqual(owned, expected);
    CFRelease(owned);
    return equal;
}

static int strings(void) {
    CFMutableStringRef title = CFStringCreateMutableCopy(NULL, 0, CFSTR("  Book-One-one  "));
    CFStringTrimWhitespace(title);
    CFRange last = CFStringFind(title, CFSTR("ONE"), kCFCompareBackwards | kCFCompareCaseInsensitive);
    if (last.location != 9 || last.length != 3) return 1;
    if (CFStringFindAndReplace(title, CFSTR("one"), CFSTR("2"), CFRangeMake(0, CFStringGetLength(title)),
                               kCFCompareCaseInsensitive) != 2) return 2;
    CFStringAppendFormat(title, NULL, CFSTR("-%d"), 42);
    CFArrayRef pieces = CFStringCreateArrayBySeparatingStrings(NULL, title, CFSTR("-"));
    if (CFArrayGetCount(pieces) != 4 ||
        !matches(CFStringCreateByCombiningStrings(NULL, pieces, CFSTR("/")), CFSTR("Book/2/2/42"))) return 3;
    CFRelease(pieces);
    CFRelease(title);

    CFLocaleRef locale = CFLocaleCreate(NULL, CFSTR("en_US"));
    if (!locale || !CFEqual(CFLocaleGetValue(locale, kCFLocaleLanguageCode), CFSTR("en"))) return 4;
    CFMutableStringRef name = CFStringCreateMutable(NULL, 0);
    const UniChar units[] = {'C', 'a', 'f', 'e', 0x301};
    CFStringAppendCharacters(name, units, 5);
    CFRange cluster = CFStringGetRangeOfComposedCharactersAtIndex(name, 4);
    if (cluster.location != 3 || cluster.length != 2) return 5;
    CFStringNormalize(name, kCFStringNormalizationFormC);
    CFStringLowercase(name, locale);
    if (CFStringGetLength(name) != 4 || CFStringGetCharacterAtIndex(name, 3) != 0xe9 ||
        CFStringCompare(CFSTR("a"), CFSTR("b"), 0) != kCFCompareLessThan) return 6;
    CFDataRef data = CFStringCreateExternalRepresentation(NULL, name, kCFStringEncodingUTF8, 0);
    if (!data || !matches(CFStringCreateFromExternalRepresentation(NULL, data, kCFStringEncodingUTF8), name)) return 7;
    CFRelease(data);
    CFRelease(name);
    CFRelease(locale);
    return 0;
}

static int paths(void) {
    CFURLRef base = CFURLCreateWithFileSystemPath(NULL, CFSTR("/tmp/sdk/docs/index.html"), kCFURLPOSIXPathStyle, 0);
    CFURLRef file = CFURLCreateWithFileSystemPathRelativeToBase(NULL, CFSTR("new file"), kCFURLPOSIXPathStyle, 0, base);
    CFURLRef text = CFURLCreateCopyAppendingPathExtension(NULL, file, CFSTR("txt"));
    if (!matches(CFURLCopyLastPathComponent(text), CFSTR("new file.txt")) ||
        !matches(CFURLCopyPathExtension(text), CFSTR("txt"))) return 10;
    CFURLRef parent = CFURLCreateCopyDeletingLastPathComponent(NULL, text);
    CFURLRef expected = CFURLCreateCopyDeletingLastPathComponent(NULL, base);
    if (!CFEqual(CFURLGetString(parent), CFURLGetString(expected))) return 11;
    const unsigned char sibling[] = "new file.txt";
    CFURLRef other = CFURLCreateFromFileSystemRepresentationRelativeToBase(NULL, sibling, sizeof sibling - 1, 0, base);
    if (!CFEqual(CFURLGetString(text), CFURLGetString(other))) return 12;
    CFURLRef folder = CFURLCreateWithFileSystemPath(NULL, CFSTR("/tmp/sdk/docs"), kCFURLPOSIXPathStyle, 1);
    CFURLRef child = CFURLCreateWithFileSystemPathRelativeToBase(NULL, CFSTR("new file.txt"), kCFURLPOSIXPathStyle, 0, folder);
    if (!CFEqual(CFURLGetString(text), CFURLGetString(child))) return 13;
    CFRelease(child);
    CFRelease(folder);
    CFRelease(other);
    CFRelease(expected);
    CFRelease(parent);
    CFRelease(text);
    CFRelease(file);
    CFRelease(base);
    return 0;
}

static int urls(void) {
    CFURLRef base = CFURLCreateWithString(NULL, CFSTR("https://example.org:8443/books/vol1/"), NULL);
    if (CFURLCreateWithString(NULL, CFSTR("wrong%2z"), base) ||
        CFURLCreateWithString(NULL, CFSTR("https://example.org/incomplete%"), NULL)) return 32;
    const unsigned char unescaped[] = "new%zz file?name=100%";
    CFURLRef repaired = CFURLCreateWithBytes(NULL, unescaped, sizeof unescaped - 1, kCFStringEncodingUTF8, base);
    if (!repaired || !CFURLGetBaseURL(repaired) ||
        !CFEqual(CFURLGetString(repaired), CFSTR("new%25zz%20file?name=100%25"))) return 33;
    CFRelease(repaired);
    CFURLRef item = CFURLCreateWithString(NULL, CFSTR("../info;detail?q=a%20b#top"), base);
    if (!item || CFURLGetPortNumber(item) != 8443 || !matches(CFURLCopyScheme(item), CFSTR("https")) ||
        !matches(CFURLCopyHostName(item), CFSTR("example.org"))) return 20;
    Boolean absolute = 1;
    if (!matches(CFURLCopyStrictPath(item, &absolute), CFSTR("../info")) || absolute ||
        !matches(CFURLCopyParameterString(item, NULL), CFSTR("detail")) ||
        !matches(CFURLCopyQueryString(item, CFSTR("")), CFSTR("q=a b")) ||
        !matches(CFURLCopyFragment(item, NULL), CFSTR("top"))) return 21;
    const unsigned char reference[] = "../info;detail?q=a%20b#top";
    unsigned char raw[sizeof reference];
    if (!CFEqual(CFURLGetString(item), CFSTR("../info;detail?q=a%20b#top")) ||
        CFURLGetBytes(item, raw, sizeof raw) != sizeof reference - 1 ||
        memcmp(reference, raw, sizeof reference - 1) ||
        CFURLGetByteRangeForComponent(item, kCFURLComponentScheme, NULL).location != kCFNotFound ||
        CFURLGetByteRangeForComponent(item, kCFURLComponentQuery, NULL).location != 15) return 26;
    CFDataRef relativeData = CFURLCreateData(NULL, item, kCFStringEncodingUTF8, 0);
    if (!relativeData || CFDataGetLength(relativeData) != sizeof reference - 1 ||
        memcmp(CFDataGetBytePtr(relativeData), reference, sizeof reference - 1)) return 31;
    CFRelease(relativeData);
    CFURLRef url = CFURLCopyAbsoluteURL(item);
    if (CFURLGetBaseURL(url) || !matches(CFURLCopyStrictPath(url, &absolute), CFSTR("books/info")) ||
        !absolute) return 27;
    CFRelease(item);
    CFURLRef fromBytes = CFURLCreateWithBytes(NULL, reference, sizeof reference - 1, kCFStringEncodingUTF8, base);
    CFURLRef direct = CFURLCreateAbsoluteURLWithBytes(NULL, reference, sizeof reference - 1,
                                                     kCFStringEncodingUTF8, base, 0);
    CFRelease(base);
    if (!CFURLGetBaseURL(fromBytes) ||
        !CFEqual(CFURLGetString(CFURLGetBaseURL(fromBytes)), CFSTR("https://example.org:8443/books/vol1/")) ||
        !direct || CFURLGetBaseURL(direct) || !CFEqual(CFURLGetString(direct), CFURLGetString(url))) return 28;
    CFURLRef queryOnly = CFURLCreateWithString(NULL, CFSTR("?q=two%20words"), direct);
    if (!queryOnly || CFURLCopyStrictPath(queryOnly, &absolute) || absolute ||
        !matches(CFURLCopyResourceSpecifier(queryOnly), CFSTR("?q=two%20words"))) return 29;
    CFRelease(queryOnly);
    CFURLRef sibling = CFURLCreateWithString(NULL, CFSTR("new%20info"), direct);
    if (!matches(CFURLCopyPath(sibling), CFSTR("new%20info")) ||
        !matches(CFURLCopyFileSystemPath(sibling, kCFURLPOSIXPathStyle), CFSTR("new info"))) return 30;
    CFRelease(sibling);
    CFRelease(direct);
    CFURLRef resolved = CFURLCopyAbsoluteURL(fromBytes);
    CFRelease(fromBytes);
    if (!CFEqual(CFURLGetString(resolved), CFURLGetString(url))) return 22;
    CFRelease(resolved);
    const char expected[] = "https://example.org:8443/books/info;detail?q=a%20b#top";
    unsigned char bytes[sizeof expected] = {0};
    CFIndex length = CFURLGetBytes(url, NULL, 0);
    if (length != sizeof expected - 1 || CFURLGetBytes(url, bytes, 2) != -1 ||
        CFURLGetBytes(url, bytes, -1) != -1 || bytes[0] != 0 ||
        CFURLGetBytes(url, bytes, length) != length || memcmp(bytes, expected, length)) return 23;
    CFRange outer;
    CFRange query = CFURLGetByteRangeForComponent(url, kCFURLComponentQuery, &outer);
    if (query.location < 1 || query.length != 7 || query.location + query.length > length ||
        outer.location != query.location - 1 || bytes[outer.location] != '?' ||
        memcmp(bytes + query.location, "q=a%20b", 7)) return 24;
    CFDataRef data = CFURLCreateData(NULL, url, kCFStringEncodingUTF8, 0);
    if (!data || CFDataGetLength(data) != length || memcmp(CFDataGetBytePtr(data), bytes, length)) return 25;
    CFRelease(data);
    CFRelease(url);
    return 0;
}

int main(void) {
    int status = strings();
    if (status) return status;
    if (!matches(CFURLCreateStringByReplacingPercentEscapes(NULL, CFSTR("%2f%C3%A9%2F"), CFSTR("/")),
                 CFSTR("%2f\xc3\xa9%2F"))) return 8;
    if (CFURLCreateStringByReplacingPercentEscapes(NULL, CFSTR("%FF"), CFSTR(""))) return 9;
    if (!matches(CFURLCreateStringByReplacingPercentEscapes(NULL, CFSTR("%20%F0%9F%98%80%2F"), CFSTR("\U0001F600")),
                 CFSTR(" %F0%9F%98%80/"))) return 14;
    status = paths();
    if (status) return status;
    status = urls();
    if (status) return status;
    puts("SDK CF URLs passed");
    return 0;
}
