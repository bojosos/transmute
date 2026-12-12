#ifndef ALCHEMY_NSPREDICATE_H
#define ALCHEMY_NSPREDICATE_H
#include "Foundation.h"
#ifdef __OBJC__
@interface NSPredicate : NSObject <NSCopying>
+ (NSPredicate *)predicateWithFormat:(NSString *)format, ...;
+ (NSPredicate *)predicateWithFormat:(NSString *)format arguments:(va_list)arguments;
+ (NSPredicate *)predicateWithFormat:(NSString *)format argumentArray:(NSArray *)arguments;
+ (NSPredicate *)predicateWithValue:(BOOL)value;
#ifdef __BLOCKS__
+ (NSPredicate *)predicateWithBlock:(BOOL (^)(id object, NSDictionary<NSString *, id> *bindings))block;
#endif
@property (readonly) NSString *predicateFormat;
- (BOOL)evaluateWithObject:(id)object;
- (BOOL)evaluateWithObject:(id)object substitutionVariables:(NSDictionary<NSString *, id> *)variables;
- (NSPredicate *)predicateWithSubstitutionVariables:(NSDictionary<NSString *, id> *)variables;
@end

typedef NSUInteger NSPredicateOperatorType;
enum {
    NSLessThanPredicateOperatorType = 0, NSLessThanOrEqualToPredicateOperatorType = 1,
    NSGreaterThanPredicateOperatorType = 2, NSGreaterThanOrEqualToPredicateOperatorType = 3,
    NSEqualToPredicateOperatorType = 4, NSNotEqualToPredicateOperatorType = 5,
    NSMatchesPredicateOperatorType = 6, NSLikePredicateOperatorType = 7,
    NSBeginsWithPredicateOperatorType = 8, NSEndsWithPredicateOperatorType = 9,
    NSInPredicateOperatorType = 10, NSContainsPredicateOperatorType = 99, NSBetweenPredicateOperatorType = 100
};
typedef NSUInteger NSComparisonPredicateModifier;
enum { NSDirectPredicateModifier = 0, NSAllPredicateModifier = 1, NSAnyPredicateModifier = 2 };
typedef NSUInteger NSComparisonPredicateOptions;
enum { NSCaseInsensitivePredicateOption = 1, NSDiacriticInsensitivePredicateOption = 2, NSNormalizedPredicateOption = 4 };
@interface NSComparisonPredicate : NSPredicate
@property (readonly) NSPredicateOperatorType predicateOperatorType;
@property (readonly) NSComparisonPredicateModifier comparisonPredicateModifier;
@property (readonly) NSComparisonPredicateOptions options;
@end
typedef NSUInteger NSCompoundPredicateType;
enum { NSNotPredicateType = 0, NSAndPredicateType = 1, NSOrPredicateType = 2 };
@interface NSCompoundPredicate : NSPredicate
+ (NSCompoundPredicate *)andPredicateWithSubpredicates:(NSArray<NSPredicate *> *)predicates;
+ (NSCompoundPredicate *)orPredicateWithSubpredicates:(NSArray<NSPredicate *> *)predicates;
+ (NSCompoundPredicate *)notPredicateWithSubpredicate:(NSPredicate *)predicate;
- (instancetype)initWithType:(NSCompoundPredicateType)type subpredicates:(NSArray<NSPredicate *> *)predicates;
@property (readonly) NSCompoundPredicateType compoundPredicateType;
@property (readonly) NSArray<NSPredicate *> *subpredicates;
@end
@interface NSArray<ObjectType> (NSPredicateSupport)
- (NSArray<ObjectType> *)filteredArrayUsingPredicate:(NSPredicate *)predicate;
@end
@interface NSMutableArray<ObjectType> (NSPredicateSupport)
- (void)filterUsingPredicate:(NSPredicate *)predicate;
@end
@interface NSSet<ObjectType> (NSPredicateSupport)
- (NSSet<ObjectType> *)filteredSetUsingPredicate:(NSPredicate *)predicate;
@end
@interface NSMutableSet<ObjectType> (NSPredicateSupport)
- (void)filterUsingPredicate:(NSPredicate *)predicate;
@end
#endif
#endif
