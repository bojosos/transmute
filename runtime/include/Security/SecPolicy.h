#ifndef ALCHEMY_SEC_POLICY_H
#define ALCHEMY_SEC_POLICY_H
#include "SecBase.h"
#ifdef __cplusplus
extern "C" {
#endif
extern const CFStringRef kSecPolicyAppleSSL, kSecPolicyAppleX509Basic, kSecPolicyAppleRevocation;
extern const CFStringRef kSecPolicyOid, kSecPolicyName, kSecPolicyClient, kSecPolicyRevocationFlags;
CFTypeID SecPolicyGetTypeID(void);
SecPolicyRef SecPolicyCreateBasicX509(void);
SecPolicyRef SecPolicyCreateSSL(Boolean, CFStringRef);
SecPolicyRef SecPolicyCreateRevocation(CFOptionFlags);
SecPolicyRef SecPolicyCreateWithProperties(CFTypeRef, CFDictionaryRef);
CFDictionaryRef SecPolicyCopyProperties(SecPolicyRef);
#ifdef __cplusplus
}
#endif
#endif
