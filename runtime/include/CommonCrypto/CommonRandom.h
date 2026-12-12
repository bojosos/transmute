#ifndef ALCHEMY_COMMON_RANDOM_H
#define ALCHEMY_COMMON_RANDOM_H
#include <stddef.h>
#include "CommonCryptoError.h"
typedef CCStatus CCRNGStatus;
#ifdef __cplusplus
extern "C" {
#endif
CCRNGStatus CCRandomGenerateBytes(void *, size_t);
#ifdef __cplusplus
}
#endif
#endif
