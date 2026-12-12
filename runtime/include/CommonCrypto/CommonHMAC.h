#ifndef ALCHEMY_COMMON_HMAC_H
#define ALCHEMY_COMMON_HMAC_H
#include <stddef.h>
#include <stdint.h>
typedef uint32_t CCHmacAlgorithm;
enum {
    kCCHmacAlgSHA1 = 0, kCCHmacAlgMD5 = 1, kCCHmacAlgSHA256 = 2,
    kCCHmacAlgSHA384 = 3, kCCHmacAlgSHA512 = 4, kCCHmacAlgSHA224 = 5
};
#define CC_HMAC_CONTEXT_SIZE 96
typedef struct { uint32_t storage[CC_HMAC_CONTEXT_SIZE]; } CCHmacContext;
#ifdef __cplusplus
extern "C" {
#endif
void CCHmac(CCHmacAlgorithm, const void *, size_t, const void *, size_t, void *);
void CCHmacInit(CCHmacContext *, CCHmacAlgorithm, const void *, size_t);
void CCHmacUpdate(CCHmacContext *, const void *, size_t);
void CCHmacFinal(CCHmacContext *, void *);
#ifdef __cplusplus
}
#endif
#endif
