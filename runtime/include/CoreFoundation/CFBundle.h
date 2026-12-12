#ifndef ALCHEMY_CFBUNDLE_H
#define ALCHEMY_CFBUNDLE_H
#include "CoreFoundation.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct __CFBundle *CFBundleRef;
CFTypeID CFBundleGetTypeID(void);
CFBundleRef CFBundleGetMainBundle(void);
CFBundleRef CFBundleGetBundleWithIdentifier(CFStringRef);
CFArrayRef CFBundleGetAllBundles(void);
CFBundleRef CFBundleCreate(CFAllocatorRef, CFURLRef);
CFArrayRef CFBundleCreateBundlesFromDirectory(CFAllocatorRef, CFURLRef, CFStringRef);
CFURLRef CFBundleCopyBundleURL(CFBundleRef);
CFURLRef CFBundleCopyExecutableURL(CFBundleRef);
CFArrayRef CFBundleCopyExecutableArchitectures(CFBundleRef);
CFArrayRef CFBundleCopyExecutableArchitecturesForURL(CFURLRef);
CFURLRef CFBundleCopyAuxiliaryExecutableURL(CFBundleRef, CFStringRef);
CFURLRef CFBundleCopyPrivateFrameworksURL(CFBundleRef);
CFURLRef CFBundleCopySharedFrameworksURL(CFBundleRef);
CFURLRef CFBundleCopySharedSupportURL(CFBundleRef);
CFURLRef CFBundleCopyBuiltInPlugInsURL(CFBundleRef);
CFURLRef CFBundleCopyResourcesDirectoryURL(CFBundleRef);
CFURLRef CFBundleCopyResourceURL(CFBundleRef, CFStringRef name, CFStringRef type, CFStringRef subdir);
CFURLRef CFBundleCopyResourceURLForLocalization(CFBundleRef, CFStringRef, CFStringRef, CFStringRef, CFStringRef);
CFArrayRef CFBundleCopyResourceURLsOfType(CFBundleRef, CFStringRef, CFStringRef);
CFStringRef CFBundleCopyLocalizedString(CFBundleRef, CFStringRef key, CFStringRef value, CFStringRef table);
CFArrayRef CFBundleCopyBundleLocalizations(CFBundleRef);
CFArrayRef CFBundleCopyPreferredLocalizationsFromArray(CFArrayRef);
CFArrayRef CFBundleCopyLocalizationsForPreferences(CFArrayRef, CFArrayRef);
CFStringRef CFBundleGetDevelopmentRegion(CFBundleRef);
CFStringRef CFBundleGetIdentifier(CFBundleRef);
CFDictionaryRef CFBundleGetInfoDictionary(CFBundleRef);
CFDictionaryRef CFBundleGetLocalInfoDictionary(CFBundleRef);
CFDictionaryRef CFBundleCopyInfoDictionaryForURL(CFURLRef);
CFDictionaryRef CFBundleCopyInfoDictionaryInDirectory(CFURLRef);
CFTypeRef CFBundleGetValueForInfoDictionaryKey(CFBundleRef, CFStringRef);
unsigned int CFBundleGetVersionNumber(CFBundleRef);
Boolean CFBundleIsExecutableLoaded(CFBundleRef);
Boolean CFBundlePreflightExecutable(CFBundleRef, CFErrorRef *);
Boolean CFBundleLoadExecutable(CFBundleRef);
Boolean CFBundleLoadExecutableAndReturnError(CFBundleRef, CFErrorRef *);
void CFBundleUnloadExecutable(CFBundleRef);
void *CFBundleGetFunctionPointerForName(CFBundleRef, CFStringRef);
void *CFBundleGetDataPointerForName(CFBundleRef, CFStringRef);
#ifdef __cplusplus
}
#endif
#endif
