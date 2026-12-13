#include <CoreFoundation/CFPropertyList.h>
#include <CoreFoundation/CFArray.h>
#include <CoreFoundation/CFDictionary.h>
#include <CoreFoundation/CFNumber.h>
#include <CoreFoundation/CFString.h>
#include <CoreFoundation/CFSet.h>
#include <CoreFoundation/CFPreferences.h>
#include <CoreFoundation/CFBundle.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(CFPropertyListFormat) == 8, "Darwin property list format ABI");
_Static_assert(sizeof(CFSetCallBacks) == 48, "Darwin set callback ABI");

static int check_key_callbacks(void) {
    CFMutableDictionaryRef retained = CFDictionaryCreateMutable(NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef pointers = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    if (!retained || !pointers) return 23;
    for (int i = 0; i < 32; ++i) {
        CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &i);
        CFDictionarySetValue(retained, n, kCFBooleanTrue);
        CFDictionarySetValue(pointers, n, kCFBooleanTrue);
        CFRelease(n);
    }
    CFMutableStringRef key = CFStringCreateMutableCopy(NULL, 0, CFSTR("name"));
    CFDictionarySetValue(retained, key, kCFBooleanTrue);
    CFDictionarySetValue(pointers, key, kCFBooleanTrue);
    if (!CFDictionaryGetValue(retained, CFSTR("name")) || CFDictionaryGetValue(pointers, CFSTR("name"))) return 24;
    CFStringAppend(key, CFSTR("s"));
    if (CFDictionaryGetValue(retained, CFSTR("name")) || !CFDictionaryGetValue(retained, CFSTR("names")) ||
        !CFDictionaryGetValue(pointers, key) || CFDictionaryGetValue(pointers, CFSTR("names"))) return 25;
    CFDictionaryRemoveValue(retained, CFSTR("names"));
    if (CFDictionaryGetCount(retained) != 32 || CFDictionaryGetValue(retained, key)) return 26;
    CFRelease(key);
    CFRelease(pointers);
    CFRelease(retained);
    return 0;
}

static int round_trip(CFDictionaryRef root, CFPropertyListFormat format) {
    CFErrorRef error = NULL;
    if (!CFPropertyListIsValid(root, format)) return 1;
    CFDataRef bytes = CFPropertyListCreateData(NULL, root, format, 0, &error);
    if (!bytes || error || CFDataGetLength(bytes) < 8) return 2;
    if (format == kCFPropertyListBinaryFormat_v1_0 && memcmp(CFDataGetBytePtr(bytes), "bplist00", 8)) return 3;
    CFPropertyListFormat actual = 0;
    CFPropertyListRef result = CFPropertyListCreateWithData(NULL, bytes, kCFPropertyListImmutable, &actual, &error);
    CFRelease(bytes);
    if (!result || error || actual != format || CFGetTypeID(result) != CFDictionaryGetTypeID()) return 4;
    CFArrayRef values = CFDictionaryGetValue(result, CFSTR("items"));
    if (!values || CFArrayGetCount(values) != 3 || !CFEqual(CFArrayGetValueAtIndex(values, 0), CFSTR("a<&b")) ||
        !CFBooleanGetValue(CFArrayGetValueAtIndex(values, 1))) return 5;
    long long decoded = 0;
    if (!CFNumberGetValue(CFArrayGetValueAtIndex(values, 2), kCFNumberSInt64Type, &decoded) ||
        decoded != -4294967301LL) return 6;
    CFMutableDictionaryRef copy = (CFMutableDictionaryRef)CFPropertyListCreateDeepCopy(
        NULL, result, kCFPropertyListMutableContainers);
    if (!copy) return 7;
    CFDictionaryRemoveValue(copy, CFSTR("items"));
    if (CFDictionaryGetCount(copy) || CFDictionaryGetCount(result) != 1) return 8;
    CFRelease(copy);
    CFRelease(result);
    return 0;
}

int main(void) {
    long long n = -4294967301LL;
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt64Type, &n);
    const void *items[] = {CFSTR("a<&b"), kCFBooleanTrue, number};
    CFArrayRef values = CFArrayCreate(NULL, items, 3, &kCFTypeArrayCallBacks);
    CFMutableDictionaryRef root = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                            &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(root, CFSTR("items"), values);
    CFRelease(number);
    CFRelease(values);
    int status = round_trip(root, kCFPropertyListXMLFormat_v1_0);
    if (status) return status;
    status = round_trip(root, kCFPropertyListBinaryFormat_v1_0);
    if (status) return 10 + status;
    CFRelease(root);

    CFMutableSetRef set = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
    CFSetAddValue(set, CFSTR("item"));
    CFSetAddValue(set, CFSTR("item"));
    if (CFSetGetCount(set) != 1 || !CFSetContainsValue(set, CFSTR("item")) ||
        CFPropertyListIsValid(set, kCFPropertyListXMLFormat_v1_0)) return 20;
    CFErrorRef error = NULL;
    if (CFPropertyListCreateData(NULL, set, kCFPropertyListXMLFormat_v1_0, 0, &error) || !error ||
        CFErrorGetCode(error) != kCFPropertyListWriteStreamError ||
        !CFEqual(CFErrorGetDomain(error), kCFErrorDomainCocoa)) return 21;
    CFRelease(error);
    CFRelease(set);

    const unsigned char broken[] = "bplist00";
    CFDataRef truncated = CFDataCreate(NULL, broken, sizeof broken - 1);
    error = NULL;
    if (CFPropertyListCreateWithData(NULL, truncated, 0, NULL, &error) || !error ||
        CFErrorGetCode(error) != kCFPropertyListReadCorruptError ||
        !CFEqual(CFErrorGetDomain(error), kCFErrorDomainCocoa)) return 22;
    CFRelease(error);
    CFRelease(truncated);
    int key_status = check_key_callbacks();
    if (key_status) return key_status;
    puts("SDK property lists passed");
    return 0;
}
