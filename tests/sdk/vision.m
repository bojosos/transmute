/* Exercise public Core ML and Vision APIs without a display or an OCR language pack. */
#import <CoreML/CoreML.h>
#import <Vision/Vision.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        NSError *error = nil;
        MLMultiArray *array = [[MLMultiArray alloc] initWithShape:@[@2, @3]
                                                       dataType:MLMultiArrayDataTypeFloat32 error:&error];
        if (error || array.count != 6 || array.strides[0].intValue != 3) return 1;
        array[@[@1, @1]] = @2.5;
        MLDictionaryFeatureProvider *features = [[MLDictionaryFeatureProvider alloc]
            initWithDictionary:@{@"input": array} error:&error];
        MLFeatureValue *input = [features featureValueForName:@"input"];
        if (error || input.type != MLFeatureTypeMultiArray || input.multiArrayValue[4].floatValue != 2.5f) return 2;

        VNRecognizeTextRequest *text = [VNRecognizeTextRequest new];
        text.recognitionLevel = VNRequestTextRecognitionLevelFast;
        text.minimumTextHeight = 0.125f;
        if (text.recognitionLevel != VNRequestTextRecognitionLevelFast || text.minimumTextHeight != 0.125f) return 3;

        CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
        CGContextRef context = CGBitmapContextCreate(NULL, 12, 8, 8, 48, rgb,
            kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
        CGColorSpaceRelease(rgb);
        if (!context) return 4;
        CGContextSetRGBFillColor(context, 0, 0, 0, 1);
        CGContextFillRect(context, CGRectMake(0, 0, 12, 8));
        CGContextSetRGBFillColor(context, 1, 1, 1, 1);
        CGContextFillRect(context, CGRectMake(2, 2, 3, 4));
        CGContextFillRect(context, CGRectMake(7, 2, 3, 4));
        CGImageRef image = CGBitmapContextCreateImage(context);
        CGContextRelease(context);
        if (!image) return 5;
        VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:image options:@{}];
        CGImageRelease(image);
        VNGenerateForegroundInstanceMaskRequest *request = [VNGenerateForegroundInstanceMaskRequest new];
        if (![handler performRequests:@[request] error:&error] || error) return 6;
        if (request.results.count != 1 || request.results[0].allInstances.count != 2) return 7;
        puts("SDK Vision passed");
    }
    return 0;
}
