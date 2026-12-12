#ifndef ALCHEMY_COMMON_CRYPTOR_H
#define ALCHEMY_COMMON_CRYPTOR_H
#include <stddef.h>
#include <stdbool.h>
#include "CommonCryptoError.h"

typedef struct _CCCryptor *CCCryptorRef;
typedef uint32_t CCOperation, CCAlgorithm, CCOptions, CCMode, CCPadding, CCModeOptions;
enum { kCCEncrypt = 0, kCCDecrypt = 1 };
enum {
    kCCAlgorithmAES = 0, kCCAlgorithmAES128 = 0, kCCAlgorithmDES = 1, kCCAlgorithm3DES = 2,
    kCCAlgorithmCAST = 3, kCCAlgorithmRC4 = 4, kCCAlgorithmRC2 = 5, kCCAlgorithmBlowfish = 6
};
enum { kCCOptionPKCS7Padding = 1, kCCOptionECBMode = 2 };
enum {
    kCCKeySizeAES128 = 16, kCCKeySizeAES192 = 24, kCCKeySizeAES256 = 32,
    kCCKeySizeDES = 8, kCCKeySize3DES = 24,
    kCCBlockSizeAES128 = 16, kCCBlockSizeDES = 8, kCCBlockSize3DES = 8
};
enum { kCCModeECB = 1, kCCModeCBC = 2, kCCModeCFB = 3, kCCModeCTR = 4,
       kCCModeOFB = 7, kCCModeRC4 = 9, kCCModeCFB8 = 10 };
enum { ccNoPadding = 0, ccPKCS7Padding = 1 };
enum { kCCModeOptionCTR_BE = 2 };

#ifdef __cplusplus
extern "C" {
#endif
CCCryptorStatus CCCrypt(CCOperation, CCAlgorithm, CCOptions, const void *key, size_t keyLength, const void *iv,
                        const void *input, size_t length, void *output, size_t capacity, size_t *written);
CCCryptorStatus CCCryptorCreate(CCOperation, CCAlgorithm, CCOptions, const void *, size_t, const void *, CCCryptorRef *);
CCCryptorStatus CCCryptorCreateWithMode(CCOperation, CCMode, CCAlgorithm, CCPadding, const void *iv,
                                      const void *key, size_t keyLength, const void *tweak, size_t tweakLength,
                                      int rounds, CCModeOptions, CCCryptorRef *);
size_t CCCryptorGetOutputLength(CCCryptorRef, size_t, bool);
CCCryptorStatus CCCryptorUpdate(CCCryptorRef, const void *, size_t, void *, size_t, size_t *);
CCCryptorStatus CCCryptorFinal(CCCryptorRef, void *, size_t, size_t *);
CCCryptorStatus CCCryptorReset(CCCryptorRef, const void *);
CCCryptorStatus CCCryptorRelease(CCCryptorRef);
#ifdef __cplusplus
}
#endif
#endif
