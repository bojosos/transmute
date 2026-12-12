#include <AudioToolbox/AudioToolbox.h>
#include <AudioUnit/AudioUnit.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreAudioTypes/CoreAudioTypes.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(AudioStreamBasicDescription) == 40 && offsetof(AudioStreamBasicDescription, mChannelsPerFrame) == 28,
               "Darwin stream description");
_Static_assert(sizeof(AudioStreamPacketDescription) == 16 && sizeof(AudioTimeStamp) == 64, "packet and time ABI");
_Static_assert(sizeof(AudioBuffer) == 16 && offsetof(AudioBufferList, mBuffers) == 8, "LP64 buffer alignment");
_Static_assert(sizeof(AudioComponentDescription) == 20 && sizeof(AURenderCallbackStruct) == 16, "Audio Unit ABI");
_Static_assert(sizeof(AudioObjectPropertyAddress) == 12 && sizeof(AudioChannelDescription) == 20, "property layouts");

/* Deliberately return short chunks, then zero packets. No audio device is opened. */
struct Source { SInt16 samples[3]; UInt32 position; };
static OSStatus supply(AudioConverterRef converter, UInt32 *packets, AudioBufferList *buffers,
                       AudioStreamPacketDescription **descriptions, void *context) {
    struct Source *source = context;
    if (!converter || !source || buffers->mNumberBuffers != 1 || !*packets) return -1;
    if (descriptions) *descriptions = NULL;
    if (source->position == 3) {
        *packets = 0;
        return noErr;
    }
    *packets = 1;
    buffers->mBuffers[0] = (AudioBuffer){1, sizeof(SInt16), &source->samples[source->position++]};
    return noErr;
}

static int convert_mono(void) {
    AudioStreamBasicDescription input = {48000, kAudioFormatLinearPCM,
        kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked, 2, 1, 2, 1, 16, 0};
    AudioStreamBasicDescription output = {48000, kAudioFormatLinearPCM,
        kAudioFormatFlagsNativeFloatPacked, 4, 1, 4, 1, 32, 0};
    AudioConverterRef converter = NULL;
    if (AudioConverterNew(&input, &output, &converter) || !converter) return 10;
    struct Source source = {{-32768, 0, 16384}, 0};
    Float32 samples[4] = {9, 9, 9, 9};
    UInt32 size = 8;
    if (AudioConverterConvertBuffer(converter, sizeof source.samples, source.samples, &size, samples) !=
        kAudioConverterErr_InvalidOutputSize || samples[0] != 9) return 11;
    size = sizeof samples;
    if (AudioConverterConvertBuffer(converter, 5, source.samples, &size, samples) !=
        kAudioConverterErr_InvalidInputSize) return 12;
    if (AudioConverterConvertBuffer(converter, sizeof source.samples, source.samples, &size, samples) ||
        size != 12 || samples[0] != -1 || samples[1] != 0 || samples[2] != 0.5f || samples[3] != 9) return 13;

    if (AudioConverterReset(converter)) return 14;
    source.samples[1] = -8192;
    AudioBufferList target = {1, {{1, sizeof samples, samples}}};
    UInt32 packets = 4;
    if (AudioConverterFillComplexBuffer(converter, supply, &source, &packets, &target, NULL) ||
        packets != 3 || source.position != 3 || target.mBuffers[0].mDataByteSize != 12 ||
        samples[0] != -1 || samples[1] != -0.25f || samples[2] != 0.5f || samples[3] != 9) return 15;
    return AudioConverterDispose(converter) ? 16 : 0;
}

static int split_stereo(void) {
    AudioStreamBasicDescription input = {44100, kAudioFormatLinearPCM,
        kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked, 4, 1, 4, 2, 16, 0};
    AudioStreamBasicDescription output = {44100, kAudioFormatLinearPCM,
        kAudioFormatFlagsNativeFloatPacked | kAudioFormatFlagIsNonInterleaved, 4, 1, 4, 2, 32, 0};
    AudioConverterRef converter = NULL;
    if (AudioConverterNew(&input, &output, &converter)) return 20;
    AudioStreamBasicDescription actual = {0};
    UInt32 size = sizeof actual;
    if (AudioConverterGetProperty(converter, kAudioConverterCurrentOutputStreamDescription, &size, &actual) ||
        size != sizeof actual || actual.mSampleRate != 44100 || actual.mChannelsPerFrame != 2 ||
        actual.mBytesPerFrame != 4 || actual.mFormatFlags != output.mFormatFlags) return 21;
    const SInt32 swap[] = {1, 0};
    Boolean writable = 0;
    if (AudioConverterGetPropertyInfo(converter, kAudioConverterChannelMap, &size, &writable) ||
        !writable || size != sizeof swap || AudioConverterSetProperty(converter, kAudioConverterChannelMap, size, swap))
        return 22;

    SInt16 stereo[] = {16384, -16384, 8192, 0};
    AudioBufferList source = {1, {{2, sizeof stereo, stereo}}};
    Float32 first[3] = {7, 7, 7}, second[3] = {8, 8, 8};
    struct { UInt32 count; AudioBuffer planes[2]; } pair = {
        2, {{1, sizeof first, first}, {1, sizeof(Float32), second}}
    };
    AudioBufferList *target = (AudioBufferList *)&pair;
    /* A short second plane must leave both samples and byte counts untouched. */
    if (AudioConverterConvertComplexBuffer(converter, 2, &source, target) != kAudioConverterErr_InvalidOutputSize ||
        first[0] != 7 || second[0] != 8 || pair.planes[0].mDataByteSize != sizeof first ||
        pair.planes[1].mDataByteSize != sizeof(Float32)) return 23;
    pair.planes[1].mDataByteSize = sizeof second;
    pair.planes[1].mData = NULL;
    if (AudioConverterConvertComplexBuffer(converter, 2, &source, target) != kAudioConverterErr_InvalidOutputSize ||
        first[0] != 7 || pair.planes[0].mDataByteSize != sizeof first) return 24;
    pair.planes[1].mData = second;
    pair.count = 1;
    if (!AudioConverterConvertComplexBuffer(converter, 2, &source, target) || first[0] != 7 || second[0] != 8) return 25;
    pair.count = 2;
    if (AudioConverterConvertComplexBuffer(converter, 2, &source, target) ||
        pair.planes[0].mDataByteSize != 8 || pair.planes[1].mDataByteSize != 8 ||
        first[0] != -0.5f || first[1] != 0 || first[2] != 7 ||
        second[0] != 0.5f || second[1] != 0.25f || second[2] != 8) return 26;
    return AudioConverterDispose(converter) ? 27 : 0;
}

/* A complete PCM wave file, 8 kHz mono with two signed 16-bit samples. */
static UInt8 wave[] = {
    'R','I','F','F', 40,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0,
    1,0, 1,0, 0x40,0x1f,0,0, 0x80,0x3e,0,0, 2,0, 16,0,
    'd','a','t','a', 4,0,0,0, 0,0x40, 0,0xc0
};
static SInt64 wave_size(void *context) { return context == wave ? sizeof wave : 0; }
static OSStatus wave_read(void *context, SInt64 offset, UInt32 requested, void *data, UInt32 *actual) {
    if (context != wave || offset < 0) return -1;
    UInt32 left = (UInt64)offset < sizeof wave ? (UInt32)(sizeof wave - offset) : 0;
    *actual = requested < left ? requested : left;
    if (*actual) memcpy(data, wave + offset, *actual);
    return noErr;
}

static int read_wave(void) {
    AudioFileID file = NULL;
    if (AudioFileOpenWithCallbacks(wave, wave_read, NULL, wave_size, NULL, kAudioFileWAVEType, &file)) return 30;
    AudioStreamBasicDescription actual = {0};
    UInt32 size = sizeof actual;
    if (AudioFileGetProperty(file, kAudioFilePropertyDataFormat, &size, &actual) ||
        actual.mFormatID != kAudioFormatLinearPCM || actual.mSampleRate != 8000 || actual.mChannelsPerFrame != 1 ||
        actual.mBitsPerChannel != 16) return 31;
    ExtAudioFileRef reader = NULL;
    if (ExtAudioFileWrapAudioFileID(file, 0, &reader)) return 32;
    AudioStreamBasicDescription client = {8000, kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked,
                                            4, 1, 4, 1, 32, 0};
    if (ExtAudioFileSetProperty(reader, kExtAudioFileProperty_ClientDataFormat, sizeof client, &client)) return 33;
    Float32 samples[3] = {0, 0, 7};
    AudioBufferList buffers = {1, {{1, sizeof samples, samples}}};
    UInt32 frames = 3;
    if (ExtAudioFileRead(reader, &frames, &buffers) || frames != 2 || samples[0] != 0.5f ||
        samples[1] != -0.5f || samples[2] != 7) return 34;
    SInt64 cursor = 0;
    if (ExtAudioFileTell(reader, &cursor) || cursor != 2 || ExtAudioFileSeek(reader, 0)) return 35;
    return ExtAudioFileDispose(reader) || AudioFileClose(file) ? 36 : 0;
}

int main(void) {
    const UInt64 ticks = AudioConvertNanosToHostTime(1000000000ULL);
    if (AudioGetHostClockFrequency() <= 0 || !AudioGetHostClockMinimumTimeDelta() ||
        AudioConvertHostTimeToNanos(ticks) != 1000000000ULL) return 1;
    /* Only inspect the component registry. Do not initialize, start or render a unit. */
    AudioComponentDescription filter = {kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput,
                                         kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponentDescription description = {0};
    AudioComponent component = AudioComponentFindNext(NULL, &filter);
    if (!component || !AudioComponentCount(&filter) || AudioComponentGetDescription(component, &description) ||
        description.componentType != filter.componentType || description.componentSubType != filter.componentSubType ||
        description.componentManufacturer != filter.componentManufacturer) return 2;

    AudioChannelLayoutTag tag = kAudioChannelLayoutTag_Stereo;
    AudioChannelBitmap bits = 0;
    UInt32 size = 0;
    if (AudioFormatGetPropertyInfo(kAudioFormatProperty_BitmapForLayoutTag, sizeof tag, &tag, &size) ||
        size != sizeof bits || AudioFormatGetProperty(kAudioFormatProperty_BitmapForLayoutTag, sizeof tag, &tag,
                                                       &size, &bits) ||
        bits != (kAudioChannelBit_Left | kAudioChannelBit_Right)) return 3;
    int status = convert_mono();
    if (status) return status;
    status = split_stereo();
    if (status) return status;
    status = read_wave();
    if (status) return status;
    puts("SDK audio passed");
    return 0;
}
