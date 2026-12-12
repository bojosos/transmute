#import <MetalFX/MetalFX.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        MTLFXSpatialScalerDescriptor *spatial = [MTLFXSpatialScalerDescriptor new];
        spatial.inputWidth = 640;
        spatial.inputHeight = 360;
        spatial.outputWidth = 1280;
        spatial.outputHeight = 720;
        spatial.colorTextureFormat = MTLPixelFormatRGBA16Float;
        spatial.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
        spatial.colorProcessingMode = MTLFXSpatialScalerColorProcessingModeLinear;
        if (spatial.inputWidth != 640 || spatial.inputHeight != 360 ||
            spatial.outputWidth != 1280 || spatial.outputHeight != 720) return 1;
        if (spatial.colorTextureFormat != MTLPixelFormatRGBA16Float ||
            spatial.outputTextureFormat != MTLPixelFormatBGRA8Unorm ||
            spatial.colorProcessingMode != MTLFXSpatialScalerColorProcessingModeLinear) return 2;

        MTLFXTemporalScalerDescriptor *temporal = [MTLFXTemporalScalerDescriptor new];
        temporal.inputContentPropertiesEnabled = YES;
        temporal.inputContentMinScale = 1.25f;
        temporal.inputContentMaxScale = 2.5f;
        temporal.depthTextureFormat = MTLPixelFormatDepth32Float;
        temporal.autoExposureEnabled = YES;
        if (!temporal.inputContentPropertiesEnabled || temporal.inputContentMinScale != 1.25f ||
            temporal.inputContentMaxScale != 2.5f) return 3;
        if (!temporal.autoExposureEnabled || temporal.depthTextureFormat != MTLPixelFormatDepth32Float) return 4;
        temporal.autoExposureEnabled = NO;
        if (temporal.autoExposureEnabled || !temporal.inputContentPropertiesEnabled) return 5;

        [temporal release];
        [spatial release];
        puts("SDK MetalFX passed");
    }
    return 0;
}
