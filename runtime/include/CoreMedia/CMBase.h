#ifndef ALCHEMY_CM_BASE_H
#define ALCHEMY_CM_BASE_H
#include <stddef.h>
#include <stdbool.h>
#include "../MacTypes.h"
#include "../CoreFoundation/CoreFoundation.h"

typedef CFIndex CMItemCount;
typedef CFIndex CMItemIndex;
typedef FourCharCode CMMediaType;
typedef FourCharCode CMVideoCodecType;
enum { kCMMediaType_Video = 0x76696465, kCMMediaType_Audio = 0x736f756e };
#endif
