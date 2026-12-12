#import <WebKit/WebKit.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        WKWebViewConfiguration *config = [[WKWebViewConfiguration alloc] init];
        if (!config.preferences.javaScriptEnabled || !config.websiteDataStore.persistent) return 1;
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        config.preferences.javaScriptEnabled = NO;
        WKWebView *view = [[WKWebView alloc] initWithFrame:NSMakeRect(0, 0, 240, 120)
                                             configuration:config];
        [config release];
        WKWebViewConfiguration *snapshot = view.configuration;
        if (!snapshot.websiteDataStore || snapshot.websiteDataStore.persistent ||
            !snapshot.preferences || snapshot.preferences.javaScriptEnabled) return 2;
        if (view.title || view.URL || view.loading || view.estimatedProgress != 0) return 3;
        view.customUserAgent = @"Alchemy SDK";
        if (![view.customUserAgent isEqualToString:@"Alchemy SDK"]) return 4;
        // No navigation or engine startup. The bridge rejects evaluation on an empty view.
        static BOOL rejected;
        [view evaluateJavaScript:@"1 + 1" completionHandler:^(id value, NSError *error) {
            rejected = value == nil && [error.domain isEqualToString:WKErrorDomain];
        }];
        [view release];
        if (!rejected) return 5;
    }
    puts("SDK WebKit passed");
    return 0;
}
