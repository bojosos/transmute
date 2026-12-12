#ifndef ALCHEMY_AU_COMPONENT_H
#define ALCHEMY_AU_COMPONENT_H
#include "AudioComponent.h"

typedef AudioComponentInstance AudioUnit;
typedef UInt32 AudioUnitPropertyID;
typedef UInt32 AudioUnitParameterID;
typedef Float32 AudioUnitParameterValue;
typedef UInt32 AudioUnitScope;
typedef UInt32 AudioUnitElement;
typedef UInt32 AudioUnitRenderActionFlags;
enum {
    kAudioUnitType_Output = 'auou', kAudioUnitManufacturer_Apple = 'appl',
    kAudioUnitSubType_DefaultOutput = 'def ', kAudioUnitSubType_SystemOutput = 'sys ',
    kAudioUnitSubType_HALOutput = 'ahal',
    kAudioUnitRenderAction_PreRender = 4, kAudioUnitRenderAction_PostRender = 8,
    kAudioUnitRenderAction_OutputIsSilence = 16,
    kAudioUnitErr_InvalidProperty = -10879, kAudioUnitErr_InvalidParameter = -10878,
    kAudioUnitErr_InvalidElement = -10877, kAudioUnitErr_NoConnection = -10876,
    kAudioUnitErr_FailedInitialization = -10875, kAudioUnitErr_TooManyFramesToProcess = -10874,
    kAudioUnitErr_FormatNotSupported = -10868, kAudioUnitErr_Uninitialized = -10867,
    kAudioUnitErr_InvalidScope = -10866, kAudioUnitErr_PropertyNotWritable = -10865
};
#ifdef __cplusplus
extern "C" {
#endif
typedef OSStatus (*AURenderCallback)(void *context, AudioUnitRenderActionFlags *flags,
    const AudioTimeStamp *time, UInt32 bus, UInt32 frames, AudioBufferList *buffers);
typedef void (*AudioUnitPropertyListenerProc)(void *context, AudioUnit unit, AudioUnitPropertyID property,
                                              AudioUnitScope scope, AudioUnitElement element);
OSStatus AudioUnitInitialize(AudioUnit unit);
OSStatus AudioUnitUninitialize(AudioUnit unit);
OSStatus AudioUnitReset(AudioUnit unit, AudioUnitScope scope, AudioUnitElement element);
OSStatus AudioUnitGetPropertyInfo(AudioUnit unit, AudioUnitPropertyID property, AudioUnitScope scope,
                                  AudioUnitElement element, UInt32 *size, Boolean *writable);
OSStatus AudioUnitGetProperty(AudioUnit unit, AudioUnitPropertyID property, AudioUnitScope scope,
                              AudioUnitElement element, void *value, UInt32 *size);
OSStatus AudioUnitSetProperty(AudioUnit unit, AudioUnitPropertyID property, AudioUnitScope scope,
                              AudioUnitElement element, const void *value, UInt32 size);
OSStatus AudioUnitGetParameter(AudioUnit unit, AudioUnitParameterID parameter, AudioUnitScope scope,
                               AudioUnitElement element, AudioUnitParameterValue *value);
OSStatus AudioUnitSetParameter(AudioUnit unit, AudioUnitParameterID parameter, AudioUnitScope scope,
                               AudioUnitElement element, AudioUnitParameterValue value, UInt32 frameOffset);
OSStatus AudioUnitAddPropertyListener(AudioUnit unit, AudioUnitPropertyID property,
                                       AudioUnitPropertyListenerProc listener, void *context);
OSStatus AudioUnitRemovePropertyListener(AudioUnit unit, AudioUnitPropertyID property,
                                          AudioUnitPropertyListenerProc listener);
OSStatus AudioUnitRemovePropertyListenerWithUserData(AudioUnit unit, AudioUnitPropertyID property,
                                                      AudioUnitPropertyListenerProc listener, void *context);
OSStatus AudioUnitAddRenderNotify(AudioUnit unit, AURenderCallback callback, void *context);
OSStatus AudioUnitRemoveRenderNotify(AudioUnit unit, AURenderCallback callback, void *context);
OSStatus AudioUnitRender(AudioUnit unit, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *time,
                          UInt32 bus, UInt32 frames, AudioBufferList *buffers);
#ifdef __cplusplus
}
#endif
#endif
