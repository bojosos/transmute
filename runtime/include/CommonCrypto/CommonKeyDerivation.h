#ifndef ALCHEMY_COMMON_KEY_DERIVATION_H
#define ALCHEMY_COMMON_KEY_DERIVATION_H
#include <stddef.h>
#include "CommonCryptoError.h"
typedef uint32_t CCPBKDFAlgorithm;
typedef uint32_t CCPseudoRandomAlgorithm;
enum { kCCPBKDF2 = 2 };
enum {
    kCCPRFHmacAlgSHA1 = 1, kCCPRFHmacAlgSHA224 = 2, kCCPRFHmacAlgSHA256 = 3,
    kCCPRFHmacAlgSHA384 = 4, kCCPRFHmacAlgSHA512 = 5
};
#ifdef __cplusplus
extern "C" {
#endif
int CCKeyDerivationPBKDF(CCPBKDFAlgorithm, const char *, size_t, const uint8_t *, size_t,
                         CCPseudoRandomAlgorithm, unsigned, uint8_t *, size_t);
unsigned CCCalibratePBKDF(CCPBKDFAlgorithm, size_t, size_t, CCPseudoRandomAlgorithm, size_t, uint32_t);
#ifdef __cplusplus
}
#endif
#endif
