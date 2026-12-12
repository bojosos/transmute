#ifndef ALCHEMY_NSBOX_H
#define ALCHEMY_NSBOX_H
#include "AppKit.h"
#ifdef __OBJC__
typedef NSUInteger NSBoxType;
enum { NSBoxPrimary = 0, NSBoxSecondary = 1, NSBoxSeparator = 2, NSBoxOldStyle = 3, NSBoxCustom = 4 };
typedef NSUInteger NSTitlePosition;
enum {
    NSNoTitle = 0, NSAboveTop = 1, NSAtTop = 2, NSBelowTop = 3,
    NSAboveBottom = 4, NSAtBottom = 5, NSBelowBottom = 6
};

@interface NSBox : NSView
@property NSBoxType boxType;
@property NSBorderType borderType;
@property NSTitlePosition titlePosition;
@property (copy) NSString *title;
@property (strong) NSView *contentView;
@property NSSize contentViewMargins;
@property (strong) NSColor *fillColor;
@property (strong) NSColor *borderColor;
@property CGFloat borderWidth;
@property CGFloat cornerRadius;
@property (getter=isTransparent) BOOL transparent;
- (void)setFrameFromContentFrame:(NSRect)frame;
@end
#endif
#endif
