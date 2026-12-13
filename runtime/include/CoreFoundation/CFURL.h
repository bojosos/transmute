#ifndef ALCHEMY_CFURL_H
#define ALCHEMY_CFURL_H
#include "CoreFoundation.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef CFIndex CFURLComponentType;
enum {
    kCFURLComponentScheme = 1, kCFURLComponentNetLocation, kCFURLComponentPath,
    kCFURLComponentResourceSpecifier, kCFURLComponentUser, kCFURLComponentPassword,
    kCFURLComponentUserInfo, kCFURLComponentHost, kCFURLComponentPort,
    kCFURLComponentParameterString, kCFURLComponentQuery, kCFURLComponentFragment
};
CFURLRef CFURLCreateWithString(CFAllocatorRef, CFStringRef, CFURLRef base);
CFURLRef CFURLCreateWithBytes(CFAllocatorRef, const unsigned char *, CFIndex, CFStringEncoding, CFURLRef base);
CFURLRef CFURLCreateAbsoluteURLWithBytes(CFAllocatorRef, const unsigned char *, CFIndex, CFStringEncoding,
                                        CFURLRef base, Boolean compatibilityMode);
CFURLRef CFURLCreateWithFileSystemPathRelativeToBase(CFAllocatorRef, CFStringRef, CFURLPathStyle,
                                                    Boolean directory, CFURLRef base);
CFURLRef CFURLCreateFromFileSystemRepresentationRelativeToBase(CFAllocatorRef, const unsigned char *, CFIndex,
                                                              Boolean directory, CFURLRef base);
CFDataRef CFURLCreateData(CFAllocatorRef, CFURLRef, CFStringEncoding, Boolean escapeWhitespace);
CFIndex CFURLGetBytes(CFURLRef, unsigned char *, CFIndex capacity);
CFRange CFURLGetByteRangeForComponent(CFURLRef, CFURLComponentType, CFRange *includingSeparators);
CFURLRef CFURLGetBaseURL(CFURLRef);
Boolean CFURLCanBeDecomposed(CFURLRef);
CFStringRef CFURLCopyScheme(CFURLRef);
CFStringRef CFURLCopyNetLocation(CFURLRef);
CFStringRef CFURLCopyUserName(CFURLRef);
CFStringRef CFURLCopyPassword(CFURLRef);
CFStringRef CFURLCopyHostName(CFURLRef);
int CFURLGetPortNumber(CFURLRef);
CFStringRef CFURLCopyPath(CFURLRef);
CFStringRef CFURLCopyStrictPath(CFURLRef, Boolean *absolute);
CFStringRef CFURLCopyResourceSpecifier(CFURLRef);
CFStringRef CFURLCopyParameterString(CFURLRef, CFStringRef leaveEscaped);
CFStringRef CFURLCopyQueryString(CFURLRef, CFStringRef leaveEscaped);
CFStringRef CFURLCopyFragment(CFURLRef, CFStringRef leaveEscaped);
CFStringRef CFURLCopyLastPathComponent(CFURLRef);
CFStringRef CFURLCopyPathExtension(CFURLRef);
CFURLRef CFURLCreateCopyAppendingPathComponent(CFAllocatorRef, CFURLRef, CFStringRef, Boolean directory);
CFURLRef CFURLCreateCopyDeletingLastPathComponent(CFAllocatorRef, CFURLRef);
CFURLRef CFURLCreateCopyAppendingPathExtension(CFAllocatorRef, CFURLRef, CFStringRef);
CFURLRef CFURLCreateCopyDeletingPathExtension(CFAllocatorRef, CFURLRef);
CFStringRef CFURLCreateStringByAddingPercentEscapes(CFAllocatorRef, CFStringRef, CFStringRef leaveUnescaped,
                                                   CFStringRef alsoEscape, CFStringEncoding);
CFStringRef CFURLCreateStringByReplacingPercentEscapes(CFAllocatorRef, CFStringRef, CFStringRef leaveEscaped);
CFStringRef CFURLCreateStringByReplacingPercentEscapesUsingEncoding(CFAllocatorRef, CFStringRef,
                                                                   CFStringRef leaveEscaped, CFStringEncoding);

extern const CFStringRef kCFURLNameKey, kCFURLLocalizedNameKey, kCFURLTypeIdentifierKey, kCFURLPathKey, kCFURLIsAliasFileKey;
extern const CFStringRef kCFURLIsRegularFileKey, kCFURLIsDirectoryKey, kCFURLIsSymbolicLinkKey, kCFURLIsHiddenKey;
extern const CFStringRef kCFURLIsReadableKey, kCFURLIsWritableKey, kCFURLIsExecutableKey;
extern const CFStringRef kCFURLFileSizeKey, kCFURLFileAllocatedSizeKey, kCFURLParentDirectoryURLKey;
extern const CFStringRef kCFURLCreationDateKey, kCFURLContentModificationDateKey;
Boolean CFURLResourceIsReachable(CFURLRef, CFErrorRef *error);
Boolean CFURLCopyResourcePropertyForKey(CFURLRef, CFStringRef key, void *value, CFErrorRef *error);
CFDictionaryRef CFURLCopyResourcePropertiesForKeys(CFURLRef, CFArrayRef keys, CFErrorRef *error);
Boolean CFURLSetResourcePropertyForKey(CFURLRef, CFStringRef key, CFTypeRef value, CFErrorRef *error);
Boolean CFURLSetResourcePropertiesForKeys(CFURLRef, CFDictionaryRef, CFErrorRef *error);
CFURLRef CFURLCreateFilePathURL(CFAllocatorRef, CFURLRef, CFErrorRef *error);
CFURLRef CFURLCreateFileReferenceURL(CFAllocatorRef, CFURLRef, CFErrorRef *error);

#ifdef __cplusplus
}
#endif
#endif
