#ifndef ALCHEMY_AUDIO_UNIT_PROPERTIES_H
#define ALCHEMY_AUDIO_UNIT_PROPERTIES_H
#include "AUComponent.h"
typedef struct AURenderCallbackStruct {
    AURenderCallback inputProc;
    void *inputProcRefCon;
} AURenderCallbackStruct;
enum {
    kAudioUnitScope_Global = 0, kAudioUnitScope_Input = 1, kAudioUnitScope_Output = 2,
    kAudioUnitProperty_SampleRate = 2, kAudioUnitProperty_StreamFormat = 8,
    kAudioUnitProperty_ElementCount = 11, kAudioUnitProperty_Latency = 12,
    kAudioUnitProperty_MaximumFramesPerSlice = 14, kAudioUnitProperty_LastRenderError = 22,
    kAudioUnitProperty_SetRenderCallback = 23, kAudioUnitProperty_ShouldAllocateBuffer = 51,
    kAudioOutputUnitProperty_CurrentDevice = 2000, kAudioOutputUnitProperty_IsRunning = 2001,
    kAudioOutputUnitProperty_ChannelMap = 2002, kAudioOutputUnitProperty_EnableIO = 2003,
    kAudioOutputUnitProperty_SetInputCallback = 2005, kAudioOutputUnitProperty_HasIO = 2006
};
#endif
