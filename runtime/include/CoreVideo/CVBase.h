#ifndef ALCHEMY_CV_BASE_H
#define ALCHEMY_CV_BASE_H
#include <stddef.h>
#include <stdbool.h>
#include "../MacTypes.h"
#include "../CoreFoundation/CoreFoundation.h"

typedef int32_t CVReturn;
typedef uint64_t CVOptionFlags;
enum {
    kCVReturnSuccess = 0, kCVReturnError = -6660, kCVReturnInvalidArgument = -6661,
    kCVReturnAllocationFailed = -6662, kCVReturnUnsupported = -6663,
    kCVReturnInvalidPixelFormat = -6680, kCVReturnInvalidSize = -6681,
    kCVReturnInvalidPixelBufferAttributes = -6682, kCVReturnWouldExceedAllocationThreshold = -6689
};
#endif
