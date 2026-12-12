#ifndef ALCHEMY_WEBKIT_H
#define ALCHEMY_WEBKIT_H
/* Public subset implemented by Alchemy's WKWebView bridge. */
#include "../AppKit/AppKit.h"

#ifdef __OBJC__
@class NSURLRequest, WKWebView;
FOUNDATION_EXPORT NSErrorDomain const WKErrorDomain;

@interface WKPreferences : NSObject
@property(nonatomic) CGFloat minimumFontSize;
@property(nonatomic) BOOL javaScriptEnabled;
@property(nonatomic) BOOL javaScriptCanOpenWindowsAutomatically;
@end

@interface WKWebsiteDataStore : NSObject
+ (WKWebsiteDataStore *)defaultDataStore;
+ (WKWebsiteDataStore *)nonPersistentDataStore;
@property(nonatomic, readonly, getter=isPersistent) BOOL persistent;
@end

@interface WKProcessPool : NSObject
@end

typedef NSInteger WKUserScriptInjectionTime;
enum { WKUserScriptInjectionTimeAtDocumentStart = 0, WKUserScriptInjectionTimeAtDocumentEnd = 1 };
@interface WKUserScript : NSObject
- (instancetype)initWithSource:(NSString *)source injectionTime:(WKUserScriptInjectionTime)time
              forMainFrameOnly:(BOOL)mainFrameOnly;
@property(nonatomic, readonly, copy) NSString *source;
@property(nonatomic, readonly) WKUserScriptInjectionTime injectionTime;
@property(nonatomic, readonly, getter=isForMainFrameOnly) BOOL forMainFrameOnly;
@end

@interface WKUserContentController : NSObject
@property(nonatomic, readonly, copy) NSArray<WKUserScript *> *userScripts;
- (void)addUserScript:(WKUserScript *)script;
- (void)removeAllUserScripts;
@end

@interface WKWebViewConfiguration : NSObject <NSCopying>
@property(nonatomic, strong) WKPreferences *preferences;
@property(nonatomic, strong) WKWebsiteDataStore *websiteDataStore;
@property(nonatomic, strong) WKProcessPool *processPool;
@property(nonatomic, strong) WKUserContentController *userContentController;
@property(nonatomic, copy) NSString *applicationNameForUserAgent;
@end

@interface WKNavigation : NSObject
@end

@protocol WKNavigationDelegate <NSObject>
@optional
- (void)webView:(WKWebView *)webView didStartProvisionalNavigation:(WKNavigation *)navigation;
- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation;
- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation
      withError:(NSError *)error;
@end

@interface WKWebView : NSView
- (instancetype)initWithFrame:(CGRect)frame configuration:(WKWebViewConfiguration *)configuration;
@property(nonatomic, readonly, copy) WKWebViewConfiguration *configuration;
@property(nonatomic, weak) id<WKNavigationDelegate> navigationDelegate;
@property(nonatomic, readonly, copy) NSString *title;
@property(nonatomic, readonly, copy) NSURL *URL;
@property(nonatomic, readonly, getter=isLoading) BOOL loading;
@property(nonatomic, readonly) double estimatedProgress;
@property(nonatomic, copy) NSString *customUserAgent;
- (WKNavigation *)loadHTMLString:(NSString *)string baseURL:(NSURL *)baseURL;
- (WKNavigation *)loadData:(NSData *)data MIMEType:(NSString *)MIMEType
     characterEncodingName:(NSString *)encoding baseURL:(NSURL *)baseURL;
- (WKNavigation *)loadFileURL:(NSURL *)URL allowingReadAccessToURL:(NSURL *)readAccessURL;
- (WKNavigation *)loadRequest:(NSURLRequest *)request;
- (WKNavigation *)reload;
- (WKNavigation *)reloadFromOrigin;
- (void)stopLoading;
#ifdef __BLOCKS__
- (void)evaluateJavaScript:(NSString *)script completionHandler:(void (^)(id, NSError *))handler;
#endif
@end
#endif
#endif
