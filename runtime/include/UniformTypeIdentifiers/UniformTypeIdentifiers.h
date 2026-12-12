#ifndef ALCHEMY_UNIFORMTYPEIDENTIFIERS_H
#define ALCHEMY_UNIFORMTYPEIDENTIFIERS_H
#include "../Foundation/Foundation.h"
#ifdef __OBJC__
@interface UTType : NSObject <NSCopying>
+ (instancetype)typeWithIdentifier:(NSString *)identifier;
+ (instancetype)typeWithFilenameExtension:(NSString *)extension;
+ (instancetype)typeWithFilenameExtension:(NSString *)extension conformingToType:(UTType *)parent;
+ (instancetype)typeWithMIMEType:(NSString *)type;
- (NSString *)identifier;
- (NSString *)preferredFilenameExtension;
- (NSString *)preferredMIMEType;
- (NSString *)localizedDescription;
- (NSSet<UTType *> *)supertypes;
- (BOOL)conformsToType:(UTType *)other;
- (BOOL)isSubtypeOfType:(UTType *)other;
- (BOOL)isSupertypeOfType:(UTType *)other;
- (BOOL)isDeclared;
- (BOOL)isDynamic;
@end
FOUNDATION_EXPORT UTType *const UTTypeData, *const UTTypeDirectory, *const UTTypeFolder;
FOUNDATION_EXPORT UTType *const UTTypeURL, *const UTTypeFileURL, *const UTTypeText, *const UTTypePlainText;
FOUNDATION_EXPORT UTType *const UTTypeJSON, *const UTTypeXML, *const UTTypeHTML, *const UTTypePDF;
FOUNDATION_EXPORT UTType *const UTTypeImage, *const UTTypeJPEG, *const UTTypePNG, *const UTTypeTIFF;
FOUNDATION_EXPORT UTType *const UTTypeAudio, *const UTTypeMovie, *const UTTypeVideo;
#endif
#endif
