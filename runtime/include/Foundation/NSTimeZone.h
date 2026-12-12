#ifndef ALCHEMY_NSTIMEZONE_H
#define ALCHEMY_NSTIMEZONE_H
#include "Foundation.h"
#ifdef __OBJC__
@interface NSTimeZone : NSObject <NSCopying>
+ (NSTimeZone *)systemTimeZone;
+ (NSTimeZone *)localTimeZone;
+ (NSTimeZone *)defaultTimeZone;
+ (void)setDefaultTimeZone:(NSTimeZone *)zone;
+ (void)resetSystemTimeZone;
+ (NSTimeZone *)timeZoneForSecondsFromGMT:(NSInteger)seconds;
+ (NSTimeZone *)timeZoneWithName:(NSString *)name;
+ (NSTimeZone *)timeZoneWithAbbreviation:(NSString *)abbreviation;
+ (NSArray<NSString *> *)knownTimeZoneNames;
+ (NSDictionary<NSString *, NSString *> *)abbreviationDictionary;
+ (void)setAbbreviationDictionary:(NSDictionary<NSString *, NSString *> *)dictionary;
@property (readonly) NSString *name;
@property (readonly) NSString *abbreviation;
@property (readonly) NSInteger secondsFromGMT;
@property (readonly, getter=isDaylightSavingTime) BOOL daylightSavingTime;
@property (readonly) NSTimeInterval daylightSavingTimeOffset;
@property (readonly) NSDate *nextDaylightSavingTimeTransition;
- (NSString *)abbreviationForDate:(NSDate *)date;
- (NSInteger)secondsFromGMTForDate:(NSDate *)date;
- (BOOL)isDaylightSavingTimeForDate:(NSDate *)date;
- (NSTimeInterval)daylightSavingTimeOffsetForDate:(NSDate *)date;
- (NSDate *)nextDaylightSavingTimeTransitionAfterDate:(NSDate *)date;
- (BOOL)isEqualToTimeZone:(NSTimeZone *)other;
@end
#endif
#endif
