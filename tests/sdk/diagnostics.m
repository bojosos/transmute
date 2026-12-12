#import <AppKit/AppKit.h>

/* Reject untyped fallbacks, incorrect selector shapes and lost generic arguments. */
void invalid(NSButton *button, NSArray<NSString *> *names, NSView *view) {
    [button setTitle:@"A" forState:0]; // expected-error {{no visible @interface for 'NSButton' declares the selector 'setTitle:forState:'}}
    button.state = @"on"; // expected-error {{incompatible pointer to integer conversion}}
    [button setFrame:NSMakePoint(0, 0)]; // expected-error {{sending 'NSPoint'}}
    NSNumber *number = names[0]; // expected-error {{incompatible pointer types initializing 'NSNumber}}
    [view.leadingAnchor constraintEqualToAnchor:view.topAnchor]; // expected-error {{incompatible pointer types sending 'NSLayoutYAxisAnchor}}
    (void)number;
}
