#ifndef ALCHEMY_SEC_BASE_H
#define ALCHEMY_SEC_BASE_H
#include <CoreFoundation/CoreFoundation.h>
#include <MacTypes.h>
typedef struct __SecCertificate *SecCertificateRef;
typedef struct __SecKey *SecKeyRef;
typedef struct __SecPolicy *SecPolicyRef;
enum { errSecSuccess = 0, errSecParam = -50, errSecAllocate = -108, errSecUnimplemented = -4,
       errSecDuplicateItem = -25299, errSecItemNotFound = -25300, errSecDecode = -26275 };
#ifdef __cplusplus
extern "C" {
#endif
CFStringRef SecCopyErrorMessageString(OSStatus, void *);
#ifdef __cplusplus
}
#endif
#endif
