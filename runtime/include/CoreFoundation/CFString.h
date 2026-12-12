#ifndef ALCHEMY_CFSTRING_H
#define ALCHEMY_CFSTRING_H
#include "CoreFoundation.h"
#include <stdarg.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef CFOptionFlags CFStringCompareFlags;
typedef CFIndex CFStringNormalizationForm;
enum {
    kCFCompareCaseInsensitive = 1, kCFCompareBackwards = 4, kCFCompareAnchored = 8,
    kCFCompareNonliteral = 16, kCFCompareLocalized = 32, kCFCompareNumerically = 64,
    kCFCompareDiacriticInsensitive = 128, kCFCompareWidthInsensitive = 256, kCFCompareForcedOrdering = 512,
    kCFStringNormalizationFormD = 0, kCFStringNormalizationFormKD = 1,
    kCFStringNormalizationFormC = 2, kCFStringNormalizationFormKC = 3,
    kCFStringEncodingMacRoman = 0, kCFStringEncodingISOLatin1 = 0x0201,
    kCFStringEncodingWindowsLatin1 = 0x0500, kCFStringEncodingUnicode = kCFStringEncodingUTF16,
    kCFStringEncodingUTF32 = 0x0c000100, kCFStringEncodingUTF32BE = 0x18000100,
    kCFStringEncodingUTF32LE = 0x1c000100, kCFStringEncodingInvalidId = 0xffffffffU
};

CFStringRef CFStringCreateWithCStringNoCopy(CFAllocatorRef, const char *, CFStringEncoding, CFAllocatorRef);
CFStringRef CFStringCreateWithCharactersNoCopy(CFAllocatorRef, const UniChar *, CFIndex, CFAllocatorRef);
CFStringRef CFStringCreateWithBytesNoCopy(CFAllocatorRef, const unsigned char *, CFIndex,
                                         CFStringEncoding, Boolean, CFAllocatorRef);
CFStringRef CFStringCreateWithFileSystemRepresentation(CFAllocatorRef, const char *);
Boolean CFStringGetFileSystemRepresentation(CFStringRef, char *, CFIndex);
CFIndex CFStringGetMaximumSizeOfFileSystemRepresentation(CFStringRef);
CFStringRef CFStringCreateFromExternalRepresentation(CFAllocatorRef, CFDataRef, CFStringEncoding);
CFDataRef CFStringCreateExternalRepresentation(CFAllocatorRef, CFStringRef, CFStringEncoding, unsigned char lossByte);
CFStringRef CFStringCreateWithFormat(CFAllocatorRef, CFDictionaryRef, CFStringRef format, ...);
CFStringRef CFStringCreateWithFormatAndArguments(CFAllocatorRef, CFDictionaryRef, CFStringRef format, va_list);
CFArrayRef CFStringCreateArrayBySeparatingStrings(CFAllocatorRef, CFStringRef, CFStringRef separator);
CFStringRef CFStringCreateByCombiningStrings(CFAllocatorRef, CFArrayRef, CFStringRef separator);

CFMutableStringRef CFStringCreateMutable(CFAllocatorRef, CFIndex maxLength);
CFMutableStringRef CFStringCreateMutableCopy(CFAllocatorRef, CFIndex maxLength, CFStringRef);
void CFStringAppend(CFMutableStringRef, CFStringRef);
void CFStringAppendCharacters(CFMutableStringRef, const UniChar *, CFIndex);
void CFStringAppendCString(CFMutableStringRef, const char *, CFStringEncoding);
void CFStringAppendFormat(CFMutableStringRef, CFDictionaryRef, CFStringRef format, ...);
void CFStringAppendFormatAndArguments(CFMutableStringRef, CFDictionaryRef, CFStringRef format, va_list);
void CFStringInsert(CFMutableStringRef, CFIndex, CFStringRef);
void CFStringDelete(CFMutableStringRef, CFRange);
void CFStringReplace(CFMutableStringRef, CFRange, CFStringRef);
void CFStringReplaceAll(CFMutableStringRef, CFStringRef);
void CFStringPad(CFMutableStringRef, CFStringRef padding, CFIndex length, CFIndex start);
void CFStringTrim(CFMutableStringRef, CFStringRef);
void CFStringTrimWhitespace(CFMutableStringRef);
void CFStringLowercase(CFMutableStringRef, CFLocaleRef);
void CFStringUppercase(CFMutableStringRef, CFLocaleRef);
void CFStringCapitalize(CFMutableStringRef, CFLocaleRef);
void CFStringNormalize(CFMutableStringRef, CFStringNormalizationForm);
void CFStringFold(CFMutableStringRef, CFStringCompareFlags, CFLocaleRef);
Boolean CFStringTransform(CFMutableStringRef, CFRange *, CFStringRef transform, Boolean reverse);
extern const CFStringRef kCFStringTransformToLatin, kCFStringTransformStripCombiningMarks, kCFStringTransformStripDiacritics;

CFComparisonResult CFStringCompareWithOptions(CFStringRef, CFStringRef, CFRange, CFStringCompareFlags);
CFComparisonResult CFStringCompareWithOptionsAndLocale(CFStringRef, CFStringRef, CFRange, CFStringCompareFlags, CFLocaleRef);
CFRange CFStringFind(CFStringRef, CFStringRef, CFStringCompareFlags);
Boolean CFStringFindWithOptions(CFStringRef, CFStringRef, CFRange, CFStringCompareFlags, CFRange *result);
Boolean CFStringFindWithOptionsAndLocale(CFStringRef, CFStringRef, CFRange, CFStringCompareFlags, CFLocaleRef, CFRange *result);
CFIndex CFStringFindAndReplace(CFMutableStringRef, CFStringRef find, CFStringRef replacement, CFRange, CFStringCompareFlags);
Boolean CFStringHasPrefix(CFStringRef, CFStringRef);
Boolean CFStringHasSuffix(CFStringRef, CFStringRef);
CFRange CFStringGetRangeOfComposedCharactersAtIndex(CFStringRef, CFIndex);
void CFStringGetLineBounds(CFStringRef, CFRange, CFIndex *start, CFIndex *end, CFIndex *contentsEnd);
void CFStringGetParagraphBounds(CFStringRef, CFRange, CFIndex *start, CFIndex *end, CFIndex *contentsEnd);
int CFStringGetIntValue(CFStringRef);
double CFStringGetDoubleValue(CFStringRef);

CFStringEncoding CFStringGetSystemEncoding(void);
CFStringEncoding CFStringGetFastestEncoding(CFStringRef);
CFStringEncoding CFStringGetSmallestEncoding(CFStringRef);
Boolean CFStringIsEncodingAvailable(CFStringEncoding);
const CFStringEncoding *CFStringGetListOfAvailableEncodings(void);
CFStringRef CFStringGetNameOfEncoding(CFStringEncoding);
CFStringRef CFStringConvertEncodingToIANACharSetName(CFStringEncoding);
CFStringEncoding CFStringConvertIANACharSetNameToEncoding(CFStringRef);
unsigned long CFStringConvertEncodingToNSStringEncoding(CFStringEncoding);
CFStringEncoding CFStringConvertNSStringEncodingToEncoding(unsigned long);
unsigned int CFStringConvertEncodingToWindowsCodepage(CFStringEncoding);
CFStringEncoding CFStringConvertWindowsCodepageToEncoding(unsigned int);

#ifdef __cplusplus
}
#endif
#endif
