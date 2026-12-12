#ifndef ALCHEMY_COREML_H
#define ALCHEMY_COREML_H
#include <Foundation/Foundation.h>

#ifdef __OBJC__
/* The CPU model loader and the feature types supported by Alchemy. */
typedef NS_ENUM(NSInteger, MLMultiArrayDataType) {
    MLMultiArrayDataTypeDouble = 0x10040,
    MLMultiArrayDataTypeFloat32 = 0x10020,
    MLMultiArrayDataTypeFloat16 = 0x10010,
    MLMultiArrayDataTypeInt32 = 0x20020
};
typedef NS_ENUM(NSInteger, MLFeatureType) {
    MLFeatureTypeInvalid = 0, MLFeatureTypeInt64 = 1, MLFeatureTypeDouble = 2,
    MLFeatureTypeString = 3, MLFeatureTypeImage = 4, MLFeatureTypeMultiArray = 5,
    MLFeatureTypeDictionary = 6
};
typedef NS_ENUM(NSInteger, MLComputeUnits) {
    MLComputeUnitsCPUOnly = 0, MLComputeUnitsCPUAndGPU = 1,
    MLComputeUnitsAll = 2, MLComputeUnitsCPUAndNeuralEngine = 3
};

@interface MLMultiArray : NSObject
- (instancetype)initWithShape:(NSArray<NSNumber *> *)shape dataType:(MLMultiArrayDataType)type error:(NSError **)error;
@property(readonly) NSInteger count;
@property(readonly) MLMultiArrayDataType dataType;
@property(readonly) NSArray<NSNumber *> *shape;
@property(readonly) NSArray<NSNumber *> *strides;
@property(readonly) void *dataPointer;
- (NSNumber *)objectAtIndexedSubscript:(NSInteger)index;
- (NSNumber *)objectForKeyedSubscript:(NSArray<NSNumber *> *)indices;
- (void)setObject:(NSNumber *)value atIndexedSubscript:(NSInteger)index;
- (void)setObject:(NSNumber *)value forKeyedSubscript:(NSArray<NSNumber *> *)indices;
#ifdef __BLOCKS__
- (instancetype)initWithDataPointer:(void *)data shape:(NSArray<NSNumber *> *)shape
                           dataType:(MLMultiArrayDataType)type strides:(NSArray<NSNumber *> *)strides
                        deallocator:(void (^)(void *))deallocator error:(NSError **)error;
- (void)getBytesWithHandler:(void (^)(const void *bytes, NSInteger size))handler;
- (void)getMutableBytesWithHandler:(void (^)(void *bytes, NSInteger size, NSArray<NSNumber *> *strides))handler;
#endif
@end

typedef struct __CVBuffer *CVPixelBufferRef;
@interface MLFeatureValue : NSObject
@property(readonly) MLFeatureType type;
@property(readonly, getter=isUndefined) BOOL undefined;
@property(readonly) int64_t int64Value;
@property(readonly) double doubleValue;
@property(readonly) NSString *stringValue;
@property(readonly) MLMultiArray *multiArrayValue;
@property(readonly) NSDictionary<id, NSNumber *> *dictionaryValue;
@property(readonly) CVPixelBufferRef imageBufferValue;
+ (instancetype)featureValueWithInt64:(int64_t)value;
+ (instancetype)featureValueWithDouble:(double)value;
+ (instancetype)featureValueWithString:(NSString *)value;
+ (instancetype)featureValueWithMultiArray:(MLMultiArray *)value;
+ (instancetype)featureValueWithPixelBuffer:(CVPixelBufferRef)value;
+ (instancetype)featureValueWithDictionary:(NSDictionary<id, NSNumber *> *)value error:(NSError **)error;
+ (instancetype)undefinedFeatureValueWithType:(MLFeatureType)type;
- (BOOL)isEqualToFeatureValue:(MLFeatureValue *)other;
@end

@protocol MLFeatureProvider <NSObject>
@property(readonly) NSSet<NSString *> *featureNames;
- (MLFeatureValue *)featureValueForName:(NSString *)name;
@end

@interface MLDictionaryFeatureProvider : NSObject <MLFeatureProvider>
- (instancetype)initWithDictionary:(NSDictionary<NSString *, id> *)dictionary error:(NSError **)error;
@property(readonly) NSDictionary<NSString *, MLFeatureValue *> *dictionary;
- (MLFeatureValue *)objectForKeyedSubscript:(NSString *)name;
@end

@interface MLMultiArrayConstraint : NSObject
@property(readonly) NSArray<NSNumber *> *shape;
@property(readonly) MLMultiArrayDataType dataType;
@end

@interface MLFeatureDescription : NSObject
@property(readonly) NSString *name;
@property(readonly) MLFeatureType type;
@property(readonly, getter=isOptional) BOOL optional;
@property(readonly) MLMultiArrayConstraint *multiArrayConstraint;
@end

@interface MLModelDescription : NSObject
@property(readonly) NSDictionary<NSString *, MLFeatureDescription *> *inputDescriptionsByName;
@property(readonly) NSDictionary<NSString *, MLFeatureDescription *> *outputDescriptionsByName;
@property(readonly) NSString *predictedFeatureName;
@property(readonly) NSString *predictedProbabilitiesName;
@end

@interface MLModelConfiguration : NSObject <NSCopying>
@property(nonatomic) MLComputeUnits computeUnits;
@property(nonatomic) BOOL allowLowPrecisionAccumulationOnGPU;
@property(nonatomic, copy) NSString *modelDisplayName;
@property(nonatomic, copy) NSString *functionName;
@end

@interface MLPredictionOptions : NSObject
@property(nonatomic) BOOL usesCPUOnly;
@property(nonatomic, copy) NSDictionary<NSString *, id> *outputBackings;
@end

@interface MLModel : NSObject
@property(readonly) MLModelDescription *modelDescription;
@property(readonly) MLModelConfiguration *configuration;
+ (NSURL *)compileModelAtURL:(NSURL *)url error:(NSError **)error;
+ (instancetype)modelWithContentsOfURL:(NSURL *)url error:(NSError **)error;
+ (instancetype)modelWithContentsOfURL:(NSURL *)url configuration:(MLModelConfiguration *)configuration error:(NSError **)error;
- (id<MLFeatureProvider>)predictionFromFeatures:(id<MLFeatureProvider>)input error:(NSError **)error;
- (id<MLFeatureProvider>)predictionFromFeatures:(id<MLFeatureProvider>)input
                                       options:(MLPredictionOptions *)options error:(NSError **)error;
#ifdef __BLOCKS__
+ (void)compileModelAtURL:(NSURL *)url completionHandler:(void (^)(NSURL *compiledURL, NSError *error))handler;
+ (void)loadContentsOfURL:(NSURL *)url configuration:(MLModelConfiguration *)configuration
        completionHandler:(void (^)(MLModel *model, NSError *error))handler;
#endif
@end
#endif
#endif
