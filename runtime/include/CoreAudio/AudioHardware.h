#ifndef ALCHEMY_AUDIO_HARDWARE_H
#define ALCHEMY_AUDIO_HARDWARE_H
#include "CoreAudioTypes.h"
#include "../CoreFoundation/CoreFoundation.h"

typedef UInt32 AudioObjectID;
typedef AudioObjectID AudioDeviceID;
typedef AudioObjectID AudioStreamID;
typedef UInt32 AudioClassID;
typedef UInt32 AudioObjectPropertySelector;
typedef UInt32 AudioObjectPropertyScope;
typedef UInt32 AudioObjectPropertyElement;
typedef struct AudioObjectPropertyAddress {
    AudioObjectPropertySelector mSelector;
    AudioObjectPropertyScope mScope;
    AudioObjectPropertyElement mElement;
} AudioObjectPropertyAddress;
enum {
    kAudioObjectUnknown = 0, kAudioObjectSystemObject = 1, kAudioObjectPropertyElementMain = 0,
    kAudioObjectPropertyElementMaster = 0, kAudioObjectPropertyScopeGlobal = 'glob',
    kAudioObjectPropertyScopeInput = 'inpt', kAudioObjectPropertyScopeOutput = 'outp',
    kAudioObjectPropertyClass = 'clas', kAudioObjectPropertyOwner = 'stdv',
    kAudioObjectPropertyName = 'lnam', kAudioObjectPropertyManufacturer = 'lmak',
    kAudioHardwarePropertyDevices = 'dev#', kAudioHardwarePropertyDefaultInputDevice = 'dIn ',
    kAudioHardwarePropertyDefaultOutputDevice = 'dOut', kAudioHardwarePropertyDefaultSystemOutputDevice = 'sOut',
    kAudioDevicePropertyDeviceUID = 'uid ', kAudioDevicePropertyDeviceIsAlive = 'livn',
    kAudioDevicePropertyNominalSampleRate = 'nsrt', kAudioDevicePropertyAvailableNominalSampleRates = 'nsr#',
    kAudioDevicePropertyBufferFrameSize = 'fsiz', kAudioDevicePropertyBufferFrameSizeRange = 'fsz#',
    kAudioDevicePropertyStreams = 'stm#', kAudioDevicePropertyStreamConfiguration = 'slay',
    kAudioStreamPropertyVirtualFormat = 'sfmt', kAudioStreamPropertyPhysicalFormat = 'pft '
};
#ifdef __cplusplus
extern "C" {
#endif
Boolean AudioObjectHasProperty(AudioObjectID object, const AudioObjectPropertyAddress *address);
OSStatus AudioObjectIsPropertySettable(AudioObjectID object, const AudioObjectPropertyAddress *address,
                                       Boolean *settable);
OSStatus AudioObjectGetPropertyDataSize(AudioObjectID object, const AudioObjectPropertyAddress *address,
                                        UInt32 qualifierSize, const void *qualifier, UInt32 *size);
OSStatus AudioObjectGetPropertyData(AudioObjectID object, const AudioObjectPropertyAddress *address,
                                    UInt32 qualifierSize, const void *qualifier, UInt32 *size, void *data);
OSStatus AudioObjectSetPropertyData(AudioObjectID object, const AudioObjectPropertyAddress *address,
                                    UInt32 qualifierSize, const void *qualifier, UInt32 size, const void *data);
#ifdef __cplusplus
}
#endif
#endif
