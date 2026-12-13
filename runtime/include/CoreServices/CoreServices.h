#ifndef ALCHEMY_CORESERVICES_H
#define ALCHEMY_CORESERVICES_H
#include "../MacTypes.h"
#include "../CoreFoundation/CoreFoundation.h"
#include "FSEvents.h"
#ifdef __cplusplus
extern "C" {
#endif
OSStatus LocaleStringToLangAndRegionCodes(const char *locale, LangCode *language, RegionCode *region);
extern const CFStringRef kUTTagClassFilenameExtension, kUTTagClassMIMEType, kUTTagClassOSType;
extern const CFStringRef kUTTypeItem, kUTTypeData, kUTTypeContent, kUTTypeDirectory, kUTTypeFolder;
extern const CFStringRef kUTTypeBundle, kUTTypeApplication, kUTTypeApplicationBundle;
extern const CFStringRef kUTTypeURL, kUTTypeFileURL, kUTTypeText, kUTTypePlainText, kUTTypeUTF8PlainText;
extern const CFStringRef kUTTypeHTML, kUTTypeXML, kUTTypeJSON, kUTTypeRTF, kUTTypePDF;
extern const CFStringRef kUTTypeImage, kUTTypeJPEG, kUTTypePNG, kUTTypeGIF, kUTTypeTIFF, kUTTypeAudio, kUTTypeMovie;
Boolean UTTypeEqual(CFStringRef first, CFStringRef second);
Boolean UTTypeConformsTo(CFStringRef type, CFStringRef parent);
Boolean UTTypeIsDeclared(CFStringRef type);
Boolean UTTypeIsDynamic(CFStringRef type);
CFStringRef UTTypeCreatePreferredIdentifierForTag(CFStringRef tagClass, CFStringRef tag, CFStringRef parent);
CFArrayRef UTTypeCreateAllIdentifiersForTag(CFStringRef tagClass, CFStringRef tag, CFStringRef parent);
CFStringRef UTTypeCopyPreferredTagWithClass(CFStringRef type, CFStringRef tagClass);
CFStringRef UTTypeCopyDescription(CFStringRef type);
CFDictionaryRef UTTypeCopyDeclaration(CFStringRef type);
#ifdef __cplusplus
}
#endif
#endif
