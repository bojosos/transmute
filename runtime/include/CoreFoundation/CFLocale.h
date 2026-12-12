#ifndef ALCHEMY_CFLOCALE_H
#define ALCHEMY_CFLOCALE_H
#include "CoreFoundation.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef CFStringRef CFLocaleKey;
typedef CFStringRef CFLocaleIdentifier;
extern const CFLocaleKey kCFLocaleIdentifier, kCFLocaleLanguageCode, kCFLocaleCountryCode;
extern const CFLocaleKey kCFLocaleScriptCode, kCFLocaleVariantCode, kCFLocaleCurrencyCode, kCFLocaleCurrencySymbol;
extern const CFLocaleKey kCFLocaleDecimalSeparator, kCFLocaleGroupingSeparator, kCFLocaleUsesMetricSystem;
CFTypeID CFLocaleGetTypeID(void);
CFLocaleRef CFLocaleCopyCurrent(void);
CFLocaleRef CFLocaleGetSystem(void);
CFLocaleRef CFLocaleCreate(CFAllocatorRef, CFLocaleIdentifier);
CFLocaleRef CFLocaleCreateCopy(CFAllocatorRef, CFLocaleRef);
CFLocaleIdentifier CFLocaleGetIdentifier(CFLocaleRef);
CFTypeRef CFLocaleGetValue(CFLocaleRef, CFLocaleKey);
CFArrayRef CFLocaleCopyPreferredLanguages(void);
CFLocaleIdentifier CFLocaleCreateCanonicalLocaleIdentifierFromString(CFAllocatorRef, CFStringRef);
CFStringRef CFLocaleCreateCanonicalLanguageIdentifierFromString(CFAllocatorRef, CFStringRef);
CFDictionaryRef CFLocaleCreateComponentsFromLocaleIdentifier(CFAllocatorRef, CFLocaleIdentifier);
CFLocaleIdentifier CFLocaleCreateLocaleIdentifierFromComponents(CFAllocatorRef, CFDictionaryRef);
#ifdef __cplusplus
}
#endif
#endif
