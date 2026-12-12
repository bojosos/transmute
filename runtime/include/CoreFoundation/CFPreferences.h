#ifndef ALCHEMY_CFPREFERENCES_H
#define ALCHEMY_CFPREFERENCES_H
#include "CoreFoundation.h"
#ifdef __cplusplus
extern "C" {
#endif
extern const CFStringRef kCFPreferencesAnyApplication, kCFPreferencesCurrentApplication;
extern const CFStringRef kCFPreferencesAnyHost, kCFPreferencesCurrentHost;
extern const CFStringRef kCFPreferencesAnyUser, kCFPreferencesCurrentUser;
CFPropertyListRef CFPreferencesCopyAppValue(CFStringRef key, CFStringRef application);
void CFPreferencesSetAppValue(CFStringRef key, CFPropertyListRef value, CFStringRef application);
Boolean CFPreferencesGetAppBooleanValue(CFStringRef key, CFStringRef application, Boolean *valid);
CFIndex CFPreferencesGetAppIntegerValue(CFStringRef key, CFStringRef application, Boolean *valid);
Boolean CFPreferencesAppValueIsForced(CFStringRef key, CFStringRef application);
Boolean CFPreferencesAppSynchronize(CFStringRef application);
CFPropertyListRef CFPreferencesCopyValue(CFStringRef key, CFStringRef application, CFStringRef user, CFStringRef host);
void CFPreferencesSetValue(CFStringRef key, CFPropertyListRef value, CFStringRef application, CFStringRef user, CFStringRef host);
void CFPreferencesSetMultiple(CFDictionaryRef updates, CFArrayRef removed, CFStringRef application, CFStringRef user, CFStringRef host);
CFArrayRef CFPreferencesCopyKeyList(CFStringRef application, CFStringRef user, CFStringRef host);
Boolean CFPreferencesSynchronize(CFStringRef application, CFStringRef user, CFStringRef host);
#ifdef __cplusplus
}
#endif
#endif
