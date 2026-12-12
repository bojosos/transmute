#ifndef ALCHEMY_AUDIO_FILE_H
#define ALCHEMY_AUDIO_FILE_H
#include "../CoreAudioTypes/CoreAudioTypes.h"
#include "../CoreFoundation/CoreFoundation.h"

typedef struct OpaqueAudioFileID *AudioFileID;
typedef UInt32 AudioFileTypeID;
typedef UInt32 AudioFilePropertyID;
typedef UInt32 AudioFileFlags;
typedef SInt8 AudioFilePermissions;
enum {
    kAudioFileReadPermission = 1, kAudioFileWritePermission = 2, kAudioFileReadWritePermission = 3,
    kAudioFileFlags_EraseFile = 1, kAudioFileFlags_DontPageAlignAudioData = 2,
    kAudioFileWAVEType = 'WAVE', kAudioFileAIFFType = 'AIFF', kAudioFileAIFCType = 'AIFC',
    kAudioFileCAFType = 'caff', kAudioFileMP3Type = 'MPG3', kAudioFileM4AType = 'm4af',
    kAudioFilePropertyFileFormat = 'ffmt', kAudioFilePropertyDataFormat = 'dfmt',
    kAudioFilePropertyAudioDataByteCount = 'bcnt', kAudioFilePropertyAudioDataPacketCount = 'pcnt',
    kAudioFilePropertyDataOffset = 'doff', kAudioFilePropertyMaximumPacketSize = 'psze',
    kAudioFilePropertyMagicCookieData = 'mgic', kAudioFilePropertyPacketSizeUpperBound = 'pkub',
    kAudioFilePropertyChannelLayout = 'cmap', kAudioFilePropertyEstimatedDuration = 'edur',
    kAudioFilePropertyBitRate = 'brat', kAudioFileEndOfFileError = -39
};
#ifdef __cplusplus
extern "C" {
#endif
typedef OSStatus (*AudioFile_ReadProc)(void *context, SInt64 offset, UInt32 requested, void *data, UInt32 *actual);
typedef OSStatus (*AudioFile_WriteProc)(void *context, SInt64 offset, UInt32 requested, const void *data, UInt32 *actual);
typedef SInt64 (*AudioFile_GetSizeProc)(void *context);
typedef OSStatus (*AudioFile_SetSizeProc)(void *context, SInt64 size);
OSStatus AudioFileOpenWithCallbacks(void *context, AudioFile_ReadProc read, AudioFile_WriteProc write,
                                     AudioFile_GetSizeProc getSize, AudioFile_SetSizeProc setSize,
                                     AudioFileTypeID hint, AudioFileID *file);
OSStatus AudioFileOpenURL(CFURLRef url, AudioFilePermissions permissions, AudioFileTypeID hint, AudioFileID *file);
OSStatus AudioFileCreateWithURL(CFURLRef url, AudioFileTypeID type, const AudioStreamBasicDescription *format,
                                 AudioFileFlags flags, AudioFileID *file);
OSStatus AudioFileClose(AudioFileID file);
OSStatus AudioFileGetPropertyInfo(AudioFileID file, AudioFilePropertyID property, UInt32 *size, UInt32 *writable);
OSStatus AudioFileGetProperty(AudioFileID file, AudioFilePropertyID property, UInt32 *size, void *value);
OSStatus AudioFileSetProperty(AudioFileID file, AudioFilePropertyID property, UInt32 size, const void *value);
OSStatus AudioFileReadBytes(AudioFileID file, Boolean cache, SInt64 offset, UInt32 *size, void *data);
OSStatus AudioFileWriteBytes(AudioFileID file, Boolean cache, SInt64 offset, UInt32 *size, const void *data);
OSStatus AudioFileReadPacketData(AudioFileID file, Boolean cache, UInt32 *size, AudioStreamPacketDescription *descriptions,
                                  SInt64 first, UInt32 *packets, void *data);
OSStatus AudioFileWritePackets(AudioFileID file, Boolean cache, UInt32 size, const AudioStreamPacketDescription *descriptions,
                                SInt64 first, UInt32 *packets, const void *data);
#ifdef __cplusplus
}
#endif
#endif
