#ifndef ALCHEMY_AUDIO_FORMAT_H
#define ALCHEMY_AUDIO_FORMAT_H
#include "../CoreAudioTypes/CoreAudioTypes.h"
#include "../CoreFoundation/CoreFoundation.h"
typedef UInt32 AudioFormatPropertyID;
enum {
    kAudioFormatProperty_FormatInfo = 'fmti', kAudioFormatProperty_FormatName = 'fnam',
    kAudioFormatProperty_FormatIsVBR = 'fvbr', kAudioFormatProperty_FormatIsExternallyFramed = 'fexf',
    kAudioFormatProperty_FormatIsEncrypted = 'cryp', kAudioFormatProperty_EncodeFormatIDs = 'acof',
    kAudioFormatProperty_DecodeFormatIDs = 'acif', kAudioFormatProperty_NumberOfChannelsForLayout = 'nchm',
    kAudioFormatProperty_ChannelLayoutForTag = 'cmpl', kAudioFormatProperty_ChannelLayoutForBitmap = 'cmpb',
    kAudioFormatProperty_BitmapForLayoutTag = 'bmtg', kAudioFormatProperty_TagsForNumberOfChannels = 'tagc',
    kAudioFormatUnsupportedPropertyError = 'prop', kAudioFormatBadPropertySizeError = '!siz',
    kAudioFormatBadSpecifierSizeError = '!spc', kAudioFormatUnsupportedDataFormatError = 'fmt?'
};
#ifdef __cplusplus
extern "C" {
#endif
OSStatus AudioFormatGetPropertyInfo(AudioFormatPropertyID property, UInt32 specifierSize, const void *specifier,
                                     UInt32 *size);
OSStatus AudioFormatGetProperty(AudioFormatPropertyID property, UInt32 specifierSize, const void *specifier,
                                 UInt32 *size, void *value);
#ifdef __cplusplus
}
#endif
#endif
