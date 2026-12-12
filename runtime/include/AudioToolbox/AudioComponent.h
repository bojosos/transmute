#ifndef ALCHEMY_AUDIO_COMPONENT_H
#define ALCHEMY_AUDIO_COMPONENT_H
#include "../CoreAudioTypes/CoreAudioTypes.h"
#include "../CoreFoundation/CoreFoundation.h"

typedef struct OpaqueAudioComponent *AudioComponent;
typedef struct OpaqueAudioComponentInstance *AudioComponentInstance;
typedef struct AudioComponentDescription {
    OSType componentType, componentSubType, componentManufacturer;
    UInt32 componentFlags, componentFlagsMask;
} AudioComponentDescription;
#ifdef __cplusplus
extern "C" {
#endif
AudioComponent AudioComponentFindNext(AudioComponent previous, const AudioComponentDescription *filter);
UInt32 AudioComponentCount(const AudioComponentDescription *filter);
OSStatus AudioComponentGetDescription(AudioComponent component, AudioComponentDescription *description);
OSStatus AudioComponentCopyName(AudioComponent component, CFStringRef *name);
OSStatus AudioComponentGetVersion(AudioComponent component, UInt32 *version);
OSStatus AudioComponentInstanceNew(AudioComponent component, AudioComponentInstance *instance);
OSStatus AudioComponentInstanceDispose(AudioComponentInstance instance);
AudioComponent AudioComponentInstanceGetComponent(AudioComponentInstance instance);
#ifdef __cplusplus
}
#endif
#endif
