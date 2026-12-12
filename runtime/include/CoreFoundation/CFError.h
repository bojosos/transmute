#ifndef ALCHEMY_CFERROR_H
#define ALCHEMY_CFERROR_H
#include "CoreFoundation.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef CFStringRef CFErrorDomain;
extern const CFErrorDomain kCFErrorDomainCocoa, kCFErrorDomainMach, kCFErrorDomainOSStatus, kCFErrorDomainPOSIX;
extern const CFStringRef kCFErrorDescriptionKey, kCFErrorLocalizedDescriptionKey, kCFErrorLocalizedFailureKey;
extern const CFStringRef kCFErrorLocalizedFailureReasonKey, kCFErrorLocalizedRecoverySuggestionKey;
extern const CFStringRef kCFErrorUnderlyingErrorKey, kCFErrorFilePathKey, kCFErrorURLKey;
CFTypeID CFErrorGetTypeID(void);
CFErrorRef CFErrorCreate(CFAllocatorRef, CFErrorDomain, CFIndex, CFDictionaryRef);
CFErrorRef CFErrorCreateWithUserInfoKeysAndValues(CFAllocatorRef, CFErrorDomain, CFIndex,
                                                  const void *const *, const void *const *, CFIndex);
CFIndex CFErrorGetCode(CFErrorRef);
CFErrorDomain CFErrorGetDomain(CFErrorRef);
CFDictionaryRef CFErrorCopyUserInfo(CFErrorRef);
CFStringRef CFErrorCopyDescription(CFErrorRef);
CFStringRef CFErrorCopyFailureReason(CFErrorRef);
CFStringRef CFErrorCopyRecoverySuggestion(CFErrorRef);
#ifdef __cplusplus
}
#endif
#endif
