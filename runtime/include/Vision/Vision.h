#ifndef ALCHEMY_VISION_H
#define ALCHEMY_VISION_H
#include <Foundation/Foundation.h>
#include <CoreGraphics/CoreGraphics.h>

#ifdef __OBJC__
FOUNDATION_EXPORT NSErrorDomain const VNErrorDomain;
typedef float VNConfidence;
typedef NSString *VNImageOption;
typedef struct __CVBuffer *CVPixelBufferRef;
typedef NS_ENUM(NSInteger, VNRequestTextRecognitionLevel) {
    VNRequestTextRecognitionLevelAccurate = 0,
    VNRequestTextRecognitionLevelFast = 1
};

@class VNRequest, VNImageRequestHandler;
@interface VNObservation : NSObject
@property(readonly) VNConfidence confidence;
@end
@interface VNDetectedObjectObservation : VNObservation
@property(readonly) CGRect boundingBox;
@end
@interface VNRectangleObservation : VNDetectedObjectObservation
@end

#ifdef __BLOCKS__
typedef void (^VNRequestCompletionHandler)(VNRequest *request, NSError *error);
#endif
@interface VNRequest : NSObject
@property(nonatomic) NSUInteger revision;
@property(nonatomic) BOOL preferBackgroundProcessing;
@property(nonatomic) BOOL usesCPUOnly;
@property(nonatomic, readonly) NSArray<VNObservation *> *results;
#ifdef __BLOCKS__
- (instancetype)initWithCompletionHandler:(VNRequestCompletionHandler)handler;
@property(nonatomic, readonly) VNRequestCompletionHandler completionHandler;
#endif
@end
@interface VNImageBasedRequest : VNRequest
@end

@interface VNRecognizedText : NSObject
@property(readonly) NSString *string;
@property(readonly) VNConfidence confidence;
@end
@interface VNRecognizedTextObservation : VNRectangleObservation
- (NSArray<VNRecognizedText *> *)topCandidates:(NSUInteger)maximumCount;
@end
@interface VNRecognizeTextRequest : VNImageBasedRequest
@property(nonatomic) VNRequestTextRecognitionLevel recognitionLevel;
@property(nonatomic, copy) NSArray<NSString *> *recognitionLanguages;
@property(nonatomic, copy) NSArray<NSString *> *customWords;
@property(nonatomic) BOOL usesLanguageCorrection;
@property(nonatomic) BOOL automaticallyDetectsLanguage;
@property(nonatomic) float minimumTextHeight;
@property(nonatomic, readonly) NSArray<VNRecognizedTextObservation *> *results;
- (NSArray<NSString *> *)supportedRecognitionLanguagesAndReturnError:(NSError **)error;
+ (NSArray<NSString *> *)supportedRecognitionLanguagesForTextRecognitionLevel:(VNRequestTextRecognitionLevel)level
                                                                    revision:(NSUInteger)revision error:(NSError **)error;
@end

@interface VNInstanceMaskObservation : VNObservation
@property(readonly) CVPixelBufferRef instanceMask;
@property(readonly) NSIndexSet *allInstances;
- (CVPixelBufferRef)generateMaskForInstances:(NSIndexSet *)instances error:(NSError **)error;
- (CVPixelBufferRef)generateScaledMaskForImageForInstances:(NSIndexSet *)instances
                                       fromRequestHandler:(VNImageRequestHandler *)handler error:(NSError **)error;
@end
@interface VNGenerateForegroundInstanceMaskRequest : VNImageBasedRequest
@property(nonatomic, readonly) NSArray<VNInstanceMaskObservation *> *results;
@end

/* The current image reader accepts upright input. */
@interface VNImageRequestHandler : NSObject
- (instancetype)initWithCGImage:(CGImageRef)image options:(NSDictionary<VNImageOption, id> *)options;
- (instancetype)initWithCVPixelBuffer:(CVPixelBufferRef)buffer options:(NSDictionary<VNImageOption, id> *)options;
- (instancetype)initWithData:(NSData *)data options:(NSDictionary<VNImageOption, id> *)options;
- (instancetype)initWithURL:(NSURL *)url options:(NSDictionary<VNImageOption, id> *)options;
- (BOOL)performRequests:(NSArray<VNRequest *> *)requests error:(NSError **)error;
@end
#endif
#endif
