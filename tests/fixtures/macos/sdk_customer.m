// Staged SDK smoke test. Use only its public headers and normal framework imports.
#import <AppKit/AppKit.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        NSString *text = [NSString stringWithUTF8String:"Alchemy"];
        NSString *message = [text stringByAppendingString:@" SDK passed"];
        if ([message length] != 18) return 1;
        NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(3, 5, [message length], 24)];
        NSRect frame = [view frame];
        [view release];
        if (frame.origin.x != 3 || frame.origin.y != 5 || frame.size.width != 18 || frame.size.height != 24)
            return 2;
        NSButton *button = [[NSButton alloc] initWithFrame:frame];
        button.title = message;
        if (![button.title isEqualToString:message]) return 3;
        [button release];
        puts([message UTF8String]);
    }
    return 0;
}
