#ifndef ALCHEMY_SEC_CERTIFICATE_H
#define ALCHEMY_SEC_CERTIFICATE_H
#include "SecBase.h"
#ifdef __cplusplus
extern "C" {
#endif
CFTypeID SecCertificateGetTypeID(void);
SecCertificateRef SecCertificateCreateWithData(CFAllocatorRef, CFDataRef);
CFDataRef SecCertificateCopyData(SecCertificateRef);
CFStringRef SecCertificateCopySubjectSummary(SecCertificateRef);
OSStatus SecCertificateCopyCommonName(SecCertificateRef, CFStringRef *);
OSStatus SecCertificateCopyEmailAddresses(SecCertificateRef, CFArrayRef *);
CFDataRef SecCertificateCopyNormalizedIssuerSequence(SecCertificateRef);
CFDataRef SecCertificateCopyNormalizedSubjectSequence(SecCertificateRef);
CFDataRef SecCertificateCopySerialNumberData(SecCertificateRef, CFErrorRef *);
SecKeyRef SecCertificateCopyKey(SecCertificateRef);
#ifdef __cplusplus
}
#endif
#endif
