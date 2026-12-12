#ifndef ALCHEMY_CV_IMAGE_BUFFER_H
#define ALCHEMY_CV_IMAGE_BUFFER_H
#include "CVBuffer.h"
#include "../CoreGraphics/CoreGraphics.h"

typedef CVBufferRef CVImageBufferRef;
#ifdef __cplusplus
extern "C" {
#endif
CGSize CVImageBufferGetEncodedSize(CVImageBufferRef);
CGSize CVImageBufferGetDisplaySize(CVImageBufferRef);
CGRect CVImageBufferGetCleanRect(CVImageBufferRef);
Boolean CVImageBufferIsFlipped(CVImageBufferRef);
#ifdef __cplusplus
}
#endif
#endif
