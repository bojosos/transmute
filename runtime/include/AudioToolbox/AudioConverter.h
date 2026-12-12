#ifndef ALCHEMY_AUDIO_CONVERTER_H
#define ALCHEMY_AUDIO_CONVERTER_H
#include "../CoreAudioTypes/CoreAudioTypes.h"

typedef struct OpaqueAudioConverter *AudioConverterRef;
typedef UInt32 AudioConverterPropertyID;
typedef struct AudioConverterPrimeInfo { UInt32 leadingFrames, trailingFrames; } AudioConverterPrimeInfo;
enum {
    kAudioConverterCurrentInputStreamDescription = 'acid', kAudioConverterCurrentOutputStreamDescription = 'acod',
    kAudioConverterPropertyMaximumInputPacketSize = 'xips', kAudioConverterPropertyMaximumOutputPacketSize = 'xops',
    kAudioConverterChannelMap = 'chmp', kAudioConverterPrimeMethod = 'prmm', kAudioConverterPrimeInfo = 'prim',
    kAudioConverterSampleRateConverterQuality = 'srcq', kAudioConverterSampleRateConverterComplexity = 'srca',
    kAudioConverterCompressionMagicCookie = 'cmgc', kAudioConverterDecompressionMagicCookie = 'dmgc',
    kAudioConverterEncodeBitRate = 'brat', kAudioConverterApplicableEncodeBitRates = 'aebr',
    kAudioConverterAvailableEncodeBitRates = 'vebr', kAudioConverterApplicableEncodeSampleRates = 'aesr',
    kAudioConverterAvailableEncodeSampleRates = 'vesr',
    kAudioConverterErr_FormatNotSupported = 'fmt?', kAudioConverterErr_PropertyNotSupported = 'prop',
    kAudioConverterErr_InvalidInputSize = 'insz', kAudioConverterErr_InvalidOutputSize = 'otsz',
    kAudioConverterErr_BadPropertySizeError = '!siz'
};

#ifdef __cplusplus
extern "C" {
#endif
typedef OSStatus (*AudioConverterComplexInputDataProc)(AudioConverterRef converter, UInt32 *packets,
    AudioBufferList *buffers, AudioStreamPacketDescription **descriptions, void *context);
OSStatus AudioConverterNew(const AudioStreamBasicDescription *source, const AudioStreamBasicDescription *target,
                            AudioConverterRef *converter);
OSStatus AudioConverterNewSpecific(const AudioStreamBasicDescription *source, const AudioStreamBasicDescription *target,
                                    UInt32 count, const AudioClassDescription *classes, AudioConverterRef *converter);
OSStatus AudioConverterDispose(AudioConverterRef converter);
OSStatus AudioConverterReset(AudioConverterRef converter);
OSStatus AudioConverterGetPropertyInfo(AudioConverterRef converter, AudioConverterPropertyID property,
                                        UInt32 *size, Boolean *writable);
OSStatus AudioConverterGetProperty(AudioConverterRef converter, AudioConverterPropertyID property,
                                    UInt32 *size, void *value);
OSStatus AudioConverterSetProperty(AudioConverterRef converter, AudioConverterPropertyID property,
                                    UInt32 size, const void *value);
OSStatus AudioConverterConvertBuffer(AudioConverterRef converter, UInt32 sourceBytes, const void *source,
                                      UInt32 *targetBytes, void *target);
OSStatus AudioConverterConvertComplexBuffer(AudioConverterRef converter, UInt32 frames,
                                             const AudioBufferList *source, AudioBufferList *target);
OSStatus AudioConverterFillComplexBuffer(AudioConverterRef converter, AudioConverterComplexInputDataProc input,
                                          void *context, UInt32 *packets, AudioBufferList *target,
                                          AudioStreamPacketDescription *descriptions);
#ifdef __cplusplus
}
#endif
#endif
