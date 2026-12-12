#ifndef ALCHEMY_METALFX_H
#define ALCHEMY_METALFX_H
/* Project-authored declarations for Alchemy's spatial and temporal scalers. */
#include "../Metal/Metal.h"

typedef NS_ENUM(NSInteger, MTLFXSpatialScalerColorProcessingMode) {
    MTLFXSpatialScalerColorProcessingModePerceptual = 0,
    MTLFXSpatialScalerColorProcessingModeLinear = 1,
    MTLFXSpatialScalerColorProcessingModeHDR = 2
};

@protocol MTLFXSpatialScalerBase <NSObject>
@property(nonatomic, readonly) NSUInteger inputWidth, inputHeight, outputWidth, outputHeight;
@property(nonatomic, readonly) MTLPixelFormat colorTextureFormat, outputTextureFormat;
@property(nonatomic, readonly) MTLTextureUsage colorTextureUsage, outputTextureUsage;
@property(nonatomic, readonly) MTLFXSpatialScalerColorProcessingMode colorProcessingMode;
@property(nonatomic) NSUInteger inputContentWidth, inputContentHeight;
@property(nonatomic, strong) id<MTLTexture> colorTexture, outputTexture;
@end

@protocol MTLFXSpatialScaler <MTLFXSpatialScalerBase>
- (void)encodeToCommandBuffer:(id<MTLCommandBuffer>)commands;
@end

@interface MTLFXSpatialScalerDescriptor : NSObject
@property(nonatomic) NSUInteger inputWidth, inputHeight, outputWidth, outputHeight;
@property(nonatomic) MTLPixelFormat colorTextureFormat, outputTextureFormat;
@property(nonatomic) MTLFXSpatialScalerColorProcessingMode colorProcessingMode;
+ (BOOL)supportsDevice:(id<MTLDevice>)device;
- (id<MTLFXSpatialScaler>)newSpatialScalerWithDevice:(id<MTLDevice>)device;
@end

@protocol MTLFXTemporalScalerBase <NSObject>
@property(nonatomic, readonly) NSUInteger inputWidth, inputHeight, outputWidth, outputHeight;
@property(nonatomic, readonly) MTLPixelFormat colorTextureFormat, outputTextureFormat;
@property(nonatomic, readonly) MTLPixelFormat depthTextureFormat, motionTextureFormat, reactiveMaskTextureFormat;
@property(nonatomic, readonly) MTLTextureUsage colorTextureUsage, outputTextureUsage;
@property(nonatomic, readonly) MTLTextureUsage depthTextureUsage, motionTextureUsage, reactiveMaskTextureUsage;
@property(nonatomic, readonly) float inputContentMinScale, inputContentMaxScale;
@property(nonatomic) NSUInteger inputContentWidth, inputContentHeight;
@property(nonatomic, strong) id<MTLTexture> colorTexture, outputTexture, depthTexture, motionTexture;
@property(nonatomic, strong) id<MTLTexture> exposureTexture, reactiveMaskTexture;
@property(nonatomic) float jitterOffsetX, jitterOffsetY, motionVectorScaleX, motionVectorScaleY, preExposure;
@property(nonatomic) BOOL reset;
@property(nonatomic, getter=isDepthReversed) BOOL depthReversed;
@end

@protocol MTLFXTemporalScaler <MTLFXTemporalScalerBase>
- (void)encodeToCommandBuffer:(id<MTLCommandBuffer>)commands;
@end

@interface MTLFXTemporalScalerDescriptor : NSObject
@property(nonatomic) NSUInteger inputWidth, inputHeight, outputWidth, outputHeight;
@property(nonatomic) MTLPixelFormat colorTextureFormat, outputTextureFormat;
@property(nonatomic) MTLPixelFormat depthTextureFormat, motionTextureFormat, reactiveMaskTextureFormat;
@property(nonatomic, getter=isAutoExposureEnabled) BOOL autoExposureEnabled;
@property(nonatomic, getter=isReactiveMaskTextureEnabled) BOOL reactiveMaskTextureEnabled;
@property(nonatomic, getter=isInputContentPropertiesEnabled) BOOL inputContentPropertiesEnabled;
@property(nonatomic) float inputContentMinScale, inputContentMaxScale;
+ (BOOL)supportsDevice:(id<MTLDevice>)device;
+ (float)supportedInputContentMinScaleForDevice:(id<MTLDevice>)device;
+ (float)supportedInputContentMaxScaleForDevice:(id<MTLDevice>)device;
- (id<MTLFXTemporalScaler>)newTemporalScalerWithDevice:(id<MTLDevice>)device;
@end

#endif
