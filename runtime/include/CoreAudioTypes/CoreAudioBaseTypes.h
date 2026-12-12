#ifndef ALCHEMY_CORE_AUDIO_BASE_TYPES_H
#define ALCHEMY_CORE_AUDIO_BASE_TYPES_H
/* Project-authored LP64 layouts shared by Alchemy's audio providers. */
#include "../MacTypes.h"
#include <stddef.h>

typedef UInt32 AudioFormatID;
typedef UInt32 AudioFormatFlags;
typedef Float32 AudioSampleType;
typedef Float32 AudioUnitSampleType;
typedef struct AudioValueRange { Float64 mMinimum, mMaximum; } AudioValueRange;
typedef struct AudioClassDescription { OSType mType, mSubType, mManufacturer; } AudioClassDescription;

typedef struct AudioStreamBasicDescription {
    Float64 mSampleRate;
    AudioFormatID mFormatID;
    AudioFormatFlags mFormatFlags;
    UInt32 mBytesPerPacket, mFramesPerPacket, mBytesPerFrame;
    UInt32 mChannelsPerFrame, mBitsPerChannel, mReserved;
} AudioStreamBasicDescription;

typedef struct AudioStreamPacketDescription {
    SInt64 mStartOffset;
    UInt32 mVariableFramesInPacket, mDataByteSize;
} AudioStreamPacketDescription;

typedef struct AudioBuffer {
    UInt32 mNumberChannels, mDataByteSize;
    void *mData;
} AudioBuffer;
typedef struct AudioBufferList {
    UInt32 mNumberBuffers;
    AudioBuffer mBuffers[1];
} AudioBufferList;

enum {
    kAudioFormatLinearPCM = 'lpcm', kAudioFormatMPEG4AAC = 'aac ', kAudioFormatAppleLossless = 'alac',
    kAudioFormatMPEGLayer3 = '.mp3', kAudioFormatFLAC = 'flac', kAudioFormatOpus = 'opus',
    kAudioFormatFlagIsFloat = 1, kAudioFormatFlagIsBigEndian = 2,
    kAudioFormatFlagIsSignedInteger = 4, kAudioFormatFlagIsPacked = 8,
    kAudioFormatFlagIsAlignedHigh = 16, kAudioFormatFlagIsNonInterleaved = 32,
    kAudioFormatFlagIsNonMixable = 64, kAudioFormatFlagsNativeEndian = 0,
    kAudioFormatFlagsNativeFloatPacked = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
    kLinearPCMFormatFlagIsFloat = kAudioFormatFlagIsFloat,
    kLinearPCMFormatFlagIsBigEndian = kAudioFormatFlagIsBigEndian,
    kLinearPCMFormatFlagIsSignedInteger = kAudioFormatFlagIsSignedInteger,
    kLinearPCMFormatFlagIsPacked = kAudioFormatFlagIsPacked,
    kLinearPCMFormatFlagIsAlignedHigh = kAudioFormatFlagIsAlignedHigh,
    kLinearPCMFormatFlagIsNonInterleaved = kAudioFormatFlagIsNonInterleaved,
    kLinearPCMFormatFlagIsNonMixable = kAudioFormatFlagIsNonMixable
};

typedef UInt32 AudioChannelLabel;
typedef UInt32 AudioChannelFlags;
typedef UInt32 AudioChannelBitmap;
typedef UInt32 AudioChannelLayoutTag;
typedef struct AudioChannelDescription {
    AudioChannelLabel mChannelLabel;
    AudioChannelFlags mChannelFlags;
    Float32 mCoordinates[3];
} AudioChannelDescription;
typedef struct AudioChannelLayout {
    AudioChannelLayoutTag mChannelLayoutTag;
    AudioChannelBitmap mChannelBitmap;
    UInt32 mNumberChannelDescriptions;
    AudioChannelDescription mChannelDescriptions[1];
} AudioChannelLayout;
enum {
    kAudioChannelLabel_Left = 1, kAudioChannelLabel_Right = 2, kAudioChannelLabel_Center = 3,
    kAudioChannelLabel_LFEScreen = 4, kAudioChannelLabel_LeftSurround = 5, kAudioChannelLabel_RightSurround = 6,
    kAudioChannelLabel_Mono = 42,
    kAudioChannelBit_Left = 1, kAudioChannelBit_Right = 2, kAudioChannelBit_Center = 4,
    kAudioChannelBit_LFEScreen = 8, kAudioChannelBit_LeftSurround = 16, kAudioChannelBit_RightSurround = 32,
    kAudioChannelLayoutTag_UseChannelDescriptions = 0, kAudioChannelLayoutTag_UseChannelBitmap = 1 << 16,
    kAudioChannelLayoutTag_Mono = (100 << 16) | 1, kAudioChannelLayoutTag_Stereo = (101 << 16) | 2,
    kAudioChannelLayoutTag_StereoHeadphones = (102 << 16) | 2, kAudioChannelLayoutTag_Quadraphonic = (108 << 16) | 4,
    kAudioChannelLayoutTag_MPEG_5_1_A = (121 << 16) | 6, kAudioChannelLayoutTag_MPEG_7_1_C = (128 << 16) | 8
};
#define AudioChannelLayoutTag_GetNumberOfChannels(tag) ((UInt32)(tag) & 0xffffU)

typedef UInt32 SMPTETimeType;
typedef UInt32 SMPTETimeFlags;
typedef struct SMPTETime {
    SInt16 mSubframes, mSubframeDivisor;
    UInt32 mCounter;
    SMPTETimeType mType;
    SMPTETimeFlags mFlags;
    SInt16 mHours, mMinutes, mSeconds, mFrames;
} SMPTETime;
typedef UInt32 AudioTimeStampFlags;
typedef struct AudioTimeStamp {
    Float64 mSampleTime;
    UInt64 mHostTime;
    Float64 mRateScalar;
    UInt64 mWordClockTime;
    SMPTETime mSMPTETime;
    AudioTimeStampFlags mFlags;
    UInt32 mReserved;
} AudioTimeStamp;
enum {
    kAudioTimeStampNothingValid = 0, kAudioTimeStampSampleTimeValid = 1, kAudioTimeStampHostTimeValid = 2,
    kAudioTimeStampRateScalarValid = 4, kAudioTimeStampWordClockTimeValid = 8, kAudioTimeStampSMPTETimeValid = 16,
    kAudioTimeStampSampleHostTimeValid = kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid
};
#endif
