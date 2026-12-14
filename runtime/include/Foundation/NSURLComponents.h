#ifndef ALCHEMY_NSURLCOMPONENTS_H
#define ALCHEMY_NSURLCOMPONENTS_H
#include "Foundation.h"
#ifdef __OBJC__
@interface NSURLQueryItem : NSObject <NSCopying>
+ (instancetype)queryItemWithName:(NSString *)name value:(NSString *)value;
- (instancetype)initWithName:(NSString *)name value:(NSString *)value;
@property (readonly) NSString *name, *value;
@end
@interface NSURLComponents : NSObject <NSCopying>
+ (instancetype)componentsWithString:(NSString *)string;
+ (instancetype)componentsWithString:(NSString *)string encodingInvalidCharacters:(BOOL)encode;
+ (instancetype)componentsWithURL:(NSURL *)url resolvingAgainstBaseURL:(BOOL)resolve;
- (instancetype)initWithString:(NSString *)string;
- (instancetype)initWithString:(NSString *)string encodingInvalidCharacters:(BOOL)encode;
- (instancetype)initWithURL:(NSURL *)url resolvingAgainstBaseURL:(BOOL)resolve;
@property (readonly) NSString *string;
@property (readonly) NSURL *URL;
- (NSURL *)URLRelativeToURL:(NSURL *)baseURL;
@property (copy) NSString *scheme, *user, *password, *host, *path, *query, *fragment;
@property (copy) NSNumber *port;
@property (copy) NSString *percentEncodedUser, *percentEncodedPassword, *percentEncodedHost;
@property (copy) NSString *percentEncodedPath, *percentEncodedQuery, *percentEncodedFragment;
@property (copy) NSArray<NSURLQueryItem *> *queryItems, *percentEncodedQueryItems;
@property (readonly) NSRange rangeOfScheme, rangeOfUser, rangeOfPassword, rangeOfHost;
@property (readonly) NSRange rangeOfPort, rangeOfPath, rangeOfQuery, rangeOfFragment;
@end
#endif
#endif
