#ifndef ALCHEMY_NSDATEINTERVAL_H
#define ALCHEMY_NSDATEINTERVAL_H
#include "Foundation.h"
#ifdef __OBJC__
@interface NSDateInterval : NSObject <NSCopying>
- (instancetype)initWithStartDate:(NSDate *)start endDate:(NSDate *)end;
- (instancetype)initWithStartDate:(NSDate *)start duration:(NSTimeInterval)duration;
@property (readonly) NSDate *startDate;
@property (readonly) NSDate *endDate;
@property (readonly) NSTimeInterval duration;
- (BOOL)containsDate:(NSDate *)date;
- (BOOL)intersectsDateInterval:(NSDateInterval *)interval;
- (NSDateInterval *)intersectionWithDateInterval:(NSDateInterval *)interval;
- (NSComparisonResult)compare:(NSDateInterval *)interval;
- (BOOL)isEqualToDateInterval:(NSDateInterval *)interval;
@end
#endif
#endif
