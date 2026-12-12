#ifndef ALCHEMY_NSLEVELINDICATOR_H
#define ALCHEMY_NSLEVELINDICATOR_H
#include "NSControl.h"
#ifdef __OBJC__
typedef NS_ENUM(NSInteger, NSLevelIndicatorStyle) {
    NSLevelIndicatorStyleRelevancy = 0, NSLevelIndicatorStyleContinuousCapacity = 1,
    NSLevelIndicatorStyleDiscreteCapacity = 2, NSLevelIndicatorStyleRating = 3
};
@interface NSLevelIndicatorCell : NSActionCell
- (instancetype)initWithLevelIndicatorStyle:(NSLevelIndicatorStyle)style;
@property NSLevelIndicatorStyle levelIndicatorStyle;
@property double minValue;
@property double maxValue;
@property double warningValue;
@property double criticalValue;
@property NSInteger numberOfTickMarks;
@property NSInteger numberOfMajorTickMarks;
- (double)tickMarkValueAtIndex:(NSInteger)index;
- (NSRect)rectOfTickMarkAtIndex:(NSInteger)index;
@end
@interface NSLevelIndicator : NSControl
@property NSLevelIndicatorStyle levelIndicatorStyle;
@property double minValue;
@property double maxValue;
@property double warningValue;
@property double criticalValue;
@property NSInteger numberOfTickMarks;
@property NSInteger numberOfMajorTickMarks;
@property BOOL drawsTieredCapacityLevels;
- (double)tickMarkValueAtIndex:(NSInteger)index;
- (NSRect)rectOfTickMarkAtIndex:(NSInteger)index;
@end
#endif
#endif
