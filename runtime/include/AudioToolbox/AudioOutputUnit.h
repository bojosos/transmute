#ifndef ALCHEMY_AUDIO_OUTPUT_UNIT_H
#define ALCHEMY_AUDIO_OUTPUT_UNIT_H
#include "AUComponent.h"
#ifdef __cplusplus
extern "C" {
#endif
OSStatus AudioOutputUnitStart(AudioUnit unit);
OSStatus AudioOutputUnitStop(AudioUnit unit);
#ifdef __cplusplus
}
#endif
#endif
