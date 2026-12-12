#ifndef ALCHEMY_EXTENDED_AUDIO_FILE_H
#define ALCHEMY_EXTENDED_AUDIO_FILE_H
#include "AudioFile.h"

typedef struct OpaqueExtAudioFile *ExtAudioFileRef;
typedef UInt32 ExtAudioFilePropertyID;
enum {
    kExtAudioFileProperty_FileDataFormat = 'ffmt', kExtAudioFileProperty_ClientDataFormat = 'cfmt',
    kExtAudioFileProperty_FileLengthFrames = '#frm', kExtAudioFileProperty_AudioFile = 'afil',
    kExtAudioFileProperty_FileChannelLayout = 'fclo', kExtAudioFileProperty_ClientChannelLayout = 'cclo'
};
#ifdef __cplusplus
extern "C" {
#endif
OSStatus ExtAudioFileOpenURL(CFURLRef url, ExtAudioFileRef *file);
OSStatus ExtAudioFileCreateWithURL(CFURLRef url, AudioFileTypeID type, const AudioStreamBasicDescription *format,
                                    const AudioChannelLayout *layout, UInt32 flags, ExtAudioFileRef *file);
OSStatus ExtAudioFileWrapAudioFileID(AudioFileID file, Boolean forWriting, ExtAudioFileRef *wrapper);
OSStatus ExtAudioFileDispose(ExtAudioFileRef file);
OSStatus ExtAudioFileGetPropertyInfo(ExtAudioFileRef file, ExtAudioFilePropertyID property, UInt32 *size, Boolean *writable);
OSStatus ExtAudioFileGetProperty(ExtAudioFileRef file, ExtAudioFilePropertyID property, UInt32 *size, void *value);
OSStatus ExtAudioFileSetProperty(ExtAudioFileRef file, ExtAudioFilePropertyID property, UInt32 size, const void *value);
OSStatus ExtAudioFileRead(ExtAudioFileRef file, UInt32 *frames, AudioBufferList *buffers);
OSStatus ExtAudioFileWrite(ExtAudioFileRef file, UInt32 frames, const AudioBufferList *buffers);
OSStatus ExtAudioFileWriteAsync(ExtAudioFileRef file, UInt32 frames, const AudioBufferList *buffers);
OSStatus ExtAudioFileSeek(ExtAudioFileRef file, SInt64 frame);
OSStatus ExtAudioFileTell(ExtAudioFileRef file, SInt64 *frame);
#ifdef __cplusplus
}
#endif
#endif
