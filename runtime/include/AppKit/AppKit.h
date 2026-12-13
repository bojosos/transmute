#ifndef ALCHEMY_APPKIT_H
#define ALCHEMY_APPKIT_H
/* Project-authored declarations for Alchemy's bounded AppKit guest ABI (GUI
 * fixtures). Selectors, layouts and numeric values follow the public
 * interface; no Apple header text is used. Extend as fixtures need. */
#include "../Foundation/Foundation.h"
#include "NSGraphics.h"
#include "NSColorSpace.h"
#include "NSImageRep.h"
#include "NSBitmapImageRep.h"
#define APPKIT_EXTERN FOUNDATION_EXPORT
APPKIT_EXTERN int NSApplicationMain(int argc, const char *argv[]);
APPKIT_EXTERN void NSBeep(void);
APPKIT_EXTERN double NSAppKitVersionNumber;

#ifdef __OBJC__
@class NSApplication, NSWindow, NSView, NSEvent, NSScreen, NSMenu, NSMenuItem, CALayer;
@class NSPasteboard;
@class NSViewController, NSWindowController, NSColor, NSImage, NSFont, NSCursor, NSToolbar;
@class NSButton, NSTextField, NSTextView, NSControl, NSCell, NSGraphicsContext, UTType;
typedef NSString *NSUserInterfaceItemIdentifier;
typedef NSInteger NSModalResponse;
enum { NSModalResponseOK = 1, NSModalResponseCancel = 0, NSModalResponseStop = -1000,
       NSModalResponseAbort = -1001, NSModalResponseContinue = -1002 };
typedef NSInteger NSControlStateValue;
enum { NSControlStateValueMixed = -1, NSControlStateValueOff = 0, NSControlStateValueOn = 1,
       NSMixedState = -1, NSOffState = 0, NSOnState = 1 };
typedef NSUInteger NSAutoresizingMaskOptions;
enum { NSViewNotSizable = 0, NSViewMinXMargin = 1, NSViewWidthSizable = 2, NSViewMaxXMargin = 4,
       NSViewMinYMargin = 8, NSViewHeightSizable = 16, NSViewMaxYMargin = 32 };
typedef NSInteger NSWindowOrderingMode;
enum { NSWindowBelow = -1, NSWindowOut = 0, NSWindowAbove = 1 };
typedef NSInteger NSWindowLevel;
enum { NSNormalWindowLevel = 0, NSFloatingWindowLevel = 3, NSModalPanelWindowLevel = 8, NSStatusWindowLevel = 25 };

typedef NSUInteger NSWindowStyleMask;
enum {
    NSWindowStyleMaskBorderless = 0, NSWindowStyleMaskTitled = 1 << 0, NSWindowStyleMaskClosable = 1 << 1,
    NSWindowStyleMaskMiniaturizable = 1 << 2, NSWindowStyleMaskResizable = 1 << 3,
    NSWindowStyleMaskUtilityWindow = 1 << 4, NSWindowStyleMaskNonactivatingPanel = 1 << 7,
    NSWindowStyleMaskFullScreen = 1 << 14, NSWindowStyleMaskFullSizeContentView = 1 << 15,
    NSBorderlessWindowMask = 0, NSTitledWindowMask = 1, NSClosableWindowMask = 2,
    NSMiniaturizableWindowMask = 4, NSResizableWindowMask = 8
};
typedef NSUInteger NSBackingStoreType;
enum { NSBackingStoreBuffered = 2 };
typedef NSUInteger NSBorderType;
enum { NSNoBorder = 0, NSLineBorder = 1, NSBezelBorder = 2, NSGrooveBorder = 3 };
typedef NSUInteger NSEventType;
enum {
    NSEventTypeLeftMouseDown = 1, NSEventTypeLeftMouseUp = 2, NSEventTypeRightMouseDown = 3,
    NSEventTypeRightMouseUp = 4, NSEventTypeMouseMoved = 5, NSEventTypeLeftMouseDragged = 6,
    NSEventTypeKeyDown = 10, NSEventTypeKeyUp = 11, NSEventTypeFlagsChanged = 12,
    NSEventTypeApplicationDefined = 15, NSEventTypeScrollWheel = 22,
    NSEventTypeRightMouseDragged = 7, NSEventTypeMouseEntered = 8, NSEventTypeMouseExited = 9,
    NSEventTypeOtherMouseDown = 25, NSEventTypeOtherMouseUp = 26, NSEventTypeOtherMouseDragged = 27
};
typedef unsigned long long NSEventMask;
#define NSEventMaskAny (~(NSEventMask)0)
enum {
    NSEventMaskLeftMouseDown = 1ULL << NSEventTypeLeftMouseDown, NSEventMaskLeftMouseUp = 1ULL << NSEventTypeLeftMouseUp,
    NSEventMaskRightMouseDown = 1ULL << NSEventTypeRightMouseDown, NSEventMaskRightMouseUp = 1ULL << NSEventTypeRightMouseUp,
    NSEventMaskMouseMoved = 1ULL << NSEventTypeMouseMoved, NSEventMaskLeftMouseDragged = 1ULL << NSEventTypeLeftMouseDragged,
    NSEventMaskKeyDown = 1ULL << NSEventTypeKeyDown, NSEventMaskKeyUp = 1ULL << NSEventTypeKeyUp,
    NSEventMaskFlagsChanged = 1ULL << NSEventTypeFlagsChanged, NSEventMaskScrollWheel = 1ULL << NSEventTypeScrollWheel,
    NSEventMaskApplicationDefined = 1ULL << NSEventTypeApplicationDefined
};
static inline NSEventMask NSEventMaskFromType(NSEventType type) { return (NSEventMask)1 << type; }
typedef NSUInteger NSEventModifierFlags;
enum {
    NSEventModifierFlagShift = 1 << 17, NSEventModifierFlagControl = 1 << 18,
    NSEventModifierFlagOption = 1 << 19, NSEventModifierFlagCommand = 1 << 20,
    NSEventModifierFlagCapsLock = 1 << 16, NSEventModifierFlagNumericPad = 1 << 21,
    NSEventModifierFlagFunction = 1 << 23, NSEventModifierFlagDeviceIndependentFlagsMask = 0xffff0000U
};
typedef NSInteger NSApplicationActivationPolicy;
enum { NSApplicationActivationPolicyRegular = 0, NSApplicationActivationPolicyAccessory = 1,
       NSApplicationActivationPolicyProhibited = 2 };
typedef NSUInteger NSApplicationTerminateReply;
enum { NSTerminateCancel = 0, NSTerminateNow = 1, NSTerminateLater = 2 };

@interface NSResponder : NSObject
- (NSResponder *)nextResponder;
- (void)setNextResponder:(NSResponder *)responder;
- (BOOL)acceptsFirstResponder;
- (BOOL)becomeFirstResponder;
- (BOOL)resignFirstResponder;
- (BOOL)performKeyEquivalent:(NSEvent *)event;
- (void)mouseEntered:(NSEvent *)event;
- (void)mouseExited:(NSEvent *)event;
- (void)mouseDown:(NSEvent *)event;
- (void)mouseUp:(NSEvent *)event;
- (void)mouseMoved:(NSEvent *)event;
- (void)mouseDragged:(NSEvent *)event;
- (void)rightMouseDown:(NSEvent *)event;
- (void)rightMouseUp:(NSEvent *)event;
- (void)rightMouseDragged:(NSEvent *)event;
- (void)otherMouseDown:(NSEvent *)event;
- (void)otherMouseUp:(NSEvent *)event;
- (void)scrollWheel:(NSEvent *)event;
- (void)keyDown:(NSEvent *)event;
- (void)keyUp:(NSEvent *)event;
- (void)flagsChanged:(NSEvent *)event;
- (void)interpretKeyEvents:(NSArray *)events;
@end

@protocol NSApplicationDelegate <NSObject>
@optional
- (void)applicationWillFinishLaunching:(NSNotification *)notification;
- (void)applicationDidFinishLaunching:(NSNotification *)notification;
- (void)applicationDidBecomeActive:(NSNotification *)notification;
- (void)applicationDidResignActive:(NSNotification *)notification;
- (void)applicationWillTerminate:(NSNotification *)notification;
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender;
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender;
@end

@interface NSApplication : NSResponder
+ (NSApplication *)sharedApplication;
- (void)setDelegate:(id)delegate;
- (id)delegate;
- (BOOL)setActivationPolicy:(NSApplicationActivationPolicy)policy;
- (NSApplicationActivationPolicy)activationPolicy;
- (BOOL)isActive;
- (BOOL)isRunning;
- (BOOL)isHidden;
- (void)hide:(id)sender;
- (void)unhide:(id)sender;
- (void)deactivate;
- (void)activateIgnoringOtherApps:(BOOL)flag;
- (void)finishLaunching;
- (void)run;
- (void)stop:(id)sender;
- (void)terminate:(id)sender;
- (NSEvent *)nextEventMatchingMask:(NSEventMask)mask untilDate:(NSDate *)expiration inMode:(NSRunLoopMode)mode
                           dequeue:(BOOL)dequeue;
- (void)sendEvent:(NSEvent *)event;
- (void)postEvent:(NSEvent *)event atStart:(BOOL)flag;
- (NSEvent *)currentEvent;
- (BOOL)sendAction:(SEL)action to:(id)target from:(id)sender;
- (void)updateWindows;
- (NSModalResponse)runModalForWindow:(NSWindow *)window;
- (void)stopModal;
- (void)stopModalWithCode:(NSModalResponse)code;
- (NSWindow *)keyWindow;
- (NSWindow *)mainWindow;
- (NSArray<NSWindow *> *)windows;
- (NSWindow *)windowWithWindowNumber:(NSInteger)number;
- (NSMenu *)mainMenu;
- (void)setMainMenu:(NSMenu *)menu;
- (NSImage *)applicationIconImage;
- (void)setApplicationIconImage:(NSImage *)image;
@end
APPKIT_EXTERN NSApplication *NSApp;
APPKIT_EXTERN NSRunLoopMode const NSEventTrackingRunLoopMode;
APPKIT_EXTERN NSRunLoopMode const NSModalPanelRunLoopMode;
APPKIT_EXTERN NSNotificationName const NSApplicationDidFinishLaunchingNotification;
APPKIT_EXTERN NSNotificationName const NSApplicationWillTerminateNotification;
APPKIT_EXTERN NSNotificationName const NSWindowWillCloseNotification;
APPKIT_EXTERN NSNotificationName const NSWindowDidResizeNotification;
APPKIT_EXTERN NSNotificationName const NSWindowDidBecomeKeyNotification;
APPKIT_EXTERN NSNotificationName const NSWindowDidResignKeyNotification;
APPKIT_EXTERN NSNotificationName const NSViewFrameDidChangeNotification;

@interface NSEvent : NSObject
+ (NSEvent *)otherEventWithType:(NSEventType)type location:(NSPoint)location modifierFlags:(NSEventModifierFlags)flags
                      timestamp:(NSTimeInterval)time windowNumber:(NSInteger)windowNumber context:(id)context
                        subtype:(short)subtype data1:(NSInteger)data1 data2:(NSInteger)data2;
+ (NSEvent *)keyEventWithType:(NSEventType)type location:(NSPoint)location modifierFlags:(NSEventModifierFlags)flags
                     timestamp:(NSTimeInterval)time windowNumber:(NSInteger)windowNumber context:(id)context
                    characters:(NSString *)characters charactersIgnoringModifiers:(NSString *)unmodified
                     isARepeat:(BOOL)repeat keyCode:(unsigned short)keyCode;
+ (NSEvent *)mouseEventWithType:(NSEventType)type location:(NSPoint)location modifierFlags:(NSEventModifierFlags)flags
                       timestamp:(NSTimeInterval)time windowNumber:(NSInteger)windowNumber context:(id)context
                     eventNumber:(NSInteger)number clickCount:(NSInteger)clicks pressure:(float)pressure;
+ (NSEventModifierFlags)modifierFlags;
+ (NSPoint)mouseLocation;
- (NSEventType)type;
- (NSEventModifierFlags)modifierFlags;
- (NSTimeInterval)timestamp;
- (NSWindow *)window;
- (NSInteger)windowNumber;
- (NSPoint)locationInWindow;
- (unsigned short)keyCode;
- (NSString *)characters;
- (NSString *)charactersIgnoringModifiers;
- (BOOL)isARepeat;
- (NSInteger)clickCount;
- (NSInteger)buttonNumber;
- (CGFloat)deltaX;
- (CGFloat)deltaY;
- (CGFloat)scrollingDeltaX;
- (CGFloat)scrollingDeltaY;
- (BOOL)hasPreciseScrollingDeltas;
- (float)pressure;
- (NSInteger)data1;
- (NSInteger)data2;
@end

@interface NSView : NSResponder
- (instancetype)initWithFrame:(NSRect)frame;
- (NSRect)frame;
- (void)setFrame:(NSRect)frame;
- (void)setFrameOrigin:(NSPoint)origin;
- (void)setFrameSize:(NSSize)size;
- (NSRect)bounds;
- (void)setBounds:(NSRect)bounds;
- (void)setBoundsOrigin:(NSPoint)origin;
- (void)setBoundsSize:(NSSize)size;
- (NSRect)visibleRect;
- (BOOL)isFlipped;
- (BOOL)isOpaque;
@property (getter=isHidden) BOOL hidden;
- (BOOL)isHiddenOrHasHiddenAncestor;
- (NSUserInterfaceItemIdentifier)identifier;
- (void)setIdentifier:(NSUserInterfaceItemIdentifier)identifier;
- (NSString *)toolTip;
- (void)setToolTip:(NSString *)toolTip;
- (NSInteger)tag;
- (NSView *)viewWithTag:(NSInteger)tag;
- (NSAutoresizingMaskOptions)autoresizingMask;
- (void)setAutoresizingMask:(NSAutoresizingMaskOptions)mask;
- (BOOL)autoresizesSubviews;
- (void)setAutoresizesSubviews:(BOOL)flag;
- (NSWindow *)window;
- (NSView *)superview;
- (NSArray<NSView *> *)subviews;
- (void)removeFromSuperview;
- (void)replaceSubview:(NSView *)oldView with:(NSView *)newView;
- (BOOL)isDescendantOf:(NSView *)view;
- (NSView *)hitTest:(NSPoint)point;
- (void)viewDidMoveToWindow;
- (void)viewDidMoveToSuperview;
- (void)setWantsLayer:(BOOL)flag;
- (BOOL)wantsLayer;
- (void)setLayer:(CALayer *)layer;
- (CALayer *)layer;
- (CALayer *)makeBackingLayer;
- (void)setNeedsDisplay:(BOOL)flag;
- (BOOL)needsDisplay;
- (void)setNeedsDisplayInRect:(NSRect)rect;
- (void)display;
- (void)displayIfNeeded;
- (void)drawRect:(NSRect)dirtyRect;
- (NSRect)convertRectToBacking:(NSRect)rect;
- (NSRect)convertRectFromBacking:(NSRect)rect;
- (NSRect)convertRect:(NSRect)rect toView:(NSView *)view;
- (NSRect)convertRect:(NSRect)rect fromView:(NSView *)view;
- (NSPoint)convertPoint:(NSPoint)point fromView:(NSView *)view;
- (NSPoint)convertPoint:(NSPoint)point toView:(NSView *)view;
- (void)addSubview:(NSView *)view;
- (void)addSubview:(NSView *)view positioned:(NSWindowOrderingMode)place relativeTo:(NSView *)other;
@end

/* NSTextInputClient (text input from key events and input methods). */
@protocol NSTextInputClient
- (void)insertText:(id)string replacementRange:(NSRange)replacementRange;
- (void)doCommandBySelector:(SEL)selector;
- (void)setMarkedText:(id)string selectedRange:(NSRange)selectedRange replacementRange:(NSRange)replacementRange;
- (void)unmarkText;
- (NSRange)selectedRange;
- (NSRange)markedRange;
- (BOOL)hasMarkedText;
- (id)attributedSubstringForProposedRange:(NSRange)range actualRange:(NSRange *)actualRange;
- (NSArray *)validAttributesForMarkedText;
- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRange *)actualRange;
- (NSUInteger)characterIndexForPoint:(NSPoint)point;
@end

@protocol NSWindowDelegate <NSObject>
@optional
- (BOOL)windowShouldClose:(NSWindow *)sender;
- (void)windowWillClose:(id)notification;
- (void)windowDidResize:(id)notification;
- (void)windowDidMove:(id)notification;
- (void)windowDidBecomeKey:(id)notification;
- (void)windowDidResignKey:(id)notification;
- (void)windowDidChangeBackingProperties:(id)notification;
- (NSSize)windowWillResize:(NSWindow *)sender toSize:(NSSize)frameSize;
@end

@interface NSWindow : NSResponder
- (instancetype)initWithContentRect:(NSRect)contentRect styleMask:(NSWindowStyleMask)style backing:(NSBackingStoreType)backing
                    defer:(BOOL)flag;
- (instancetype)initWithContentRect:(NSRect)rect styleMask:(NSWindowStyleMask)style
                            backing:(NSBackingStoreType)backing defer:(BOOL)flag screen:(NSScreen *)screen;
- (NSWindowStyleMask)styleMask;
- (void)setStyleMask:(NSWindowStyleMask)style;
- (NSWindowLevel)level;
- (void)setLevel:(NSWindowLevel)level;
- (NSColor *)backgroundColor;
- (void)setBackgroundColor:(NSColor *)color;
@property (getter=isOpaque) BOOL opaque;
- (BOOL)hasShadow;
- (void)setHasShadow:(BOOL)flag;
- (void)setTitle:(NSString *)title;
- (NSString *)title;
- (void)setDelegate:(id)delegate;
- (id)delegate;
- (void)setContentView:(NSView *)view;
- (NSView *)contentView;
- (NSViewController *)contentViewController;
- (void)setContentViewController:(NSViewController *)controller;
- (NSWindowController *)windowController;
- (NSRect)frame;
- (NSRect)contentRectForFrameRect:(NSRect)frame;
- (NSRect)frameRectForContentRect:(NSRect)content;
- (void)setFrame:(NSRect)frame display:(BOOL)flag;
- (void)setFrame:(NSRect)frame display:(BOOL)flag animate:(BOOL)animate;
- (void)setFrameOrigin:(NSPoint)origin;
- (void)setFrameTopLeftPoint:(NSPoint)point;
- (NSSize)minSize;
- (void)setMinSize:(NSSize)size;
- (NSSize)maxSize;
- (void)setMaxSize:(NSSize)size;
- (void)setContentSize:(NSSize)size;
- (CGFloat)backingScaleFactor;
- (NSRect)convertRectToBacking:(NSRect)rect;
- (NSInteger)windowNumber;
- (NSScreen *)screen;
- (NSRect)convertRectToScreen:(NSRect)rect;
- (NSRect)convertRectFromScreen:(NSRect)rect;
- (NSResponder *)firstResponder;
- (void)makeKeyWindow;
- (void)makeMainWindow;
- (void)orderFrontRegardless;
- (void)orderBack:(id)sender;
- (void)makeKeyAndOrderFront:(id)sender;
- (void)orderFront:(id)sender;
- (void)orderOut:(id)sender;
- (void)close;
- (void)performClose:(id)sender;
- (void)miniaturize:(id)sender;
- (void)deminiaturize:(id)sender;
- (void)toggleFullScreen:(id)sender;
- (BOOL)isVisible;
- (BOOL)isKeyWindow;
- (BOOL)isMainWindow;
- (BOOL)isMiniaturized;
@property (getter=isReleasedWhenClosed) BOOL releasedWhenClosed;
- (BOOL)acceptsMouseMovedEvents;
- (void)setAcceptsMouseMovedEvents:(BOOL)flag;
- (BOOL)makeFirstResponder:(NSResponder *)responder;
- (void)center;
@end

@interface NSScreen : NSObject
+ (NSScreen *)mainScreen;
+ (NSArray<NSScreen *> *)screens;
- (NSRect)frame;
- (NSRect)visibleFrame;
- (CGFloat)backingScaleFactor;
@end

@interface NSMenu : NSObject
- (instancetype)initWithTitle:(NSString *)title;
- (NSString *)title;
- (void)setTitle:(NSString *)title;
- (id)delegate;
- (void)setDelegate:(id)delegate;
- (BOOL)autoenablesItems;
- (void)setAutoenablesItems:(BOOL)flag;
- (NSInteger)numberOfItems;
- (NSArray<NSMenuItem *> *)itemArray;
- (NSMenuItem *)itemAtIndex:(NSInteger)index;
- (NSMenuItem *)itemWithTag:(NSInteger)tag;
- (NSMenuItem *)itemWithTitle:(NSString *)title;
- (void)addItem:(NSMenuItem *)item;
- (NSMenuItem *)addItemWithTitle:(NSString *)title action:(SEL)action keyEquivalent:(NSString *)key;
- (void)insertItem:(NSMenuItem *)item atIndex:(NSInteger)index;
- (void)removeItem:(NSMenuItem *)item;
- (void)removeItemAtIndex:(NSInteger)index;
- (void)removeAllItems;
- (void)performActionForItemAtIndex:(NSInteger)index;
- (void)update;
@end
@interface NSMenuItem : NSObject
+ (NSMenuItem *)separatorItem;
- (instancetype)initWithTitle:(NSString *)title action:(SEL)action keyEquivalent:(NSString *)key;
@property (copy) NSString *title;
@property (copy) NSString *keyEquivalent;
@property NSEventModifierFlags keyEquivalentModifierMask;
@property (assign) id target;
@property SEL action;
@property NSInteger tag;
@property (getter=isEnabled) BOOL enabled;
@property (getter=isHidden) BOOL hidden;
@property NSControlStateValue state;
@property (strong) id representedObject;
@property (strong) NSImage *image;
@property (strong) NSMenu *submenu;
- (NSMenu *)menu;
- (BOOL)isSeparatorItem;
@end
@protocol NSMenuDelegate <NSObject>
@optional
- (void)menuNeedsUpdate:(NSMenu *)menu;
- (void)menuWillOpen:(NSMenu *)menu;
- (void)menuDidClose:(NSMenu *)menu;
@end

@interface NSViewController : NSResponder
- (instancetype)initWithNibName:(NSString *)name bundle:(NSBundle *)bundle;
@property (strong) NSView *view;
@property (copy) NSString *title;
@property (strong) id representedObject;
@property NSSize preferredContentSize;
- (BOOL)isViewLoaded;
- (void)loadView;
- (void)viewDidLoad;
- (void)viewWillAppear;
- (void)viewDidAppear;
- (void)viewWillDisappear;
- (void)viewDidDisappear;
- (NSViewController *)parentViewController;
- (NSArray<NSViewController *> *)childViewControllers;
- (void)addChildViewController:(NSViewController *)controller;
- (void)removeFromParentViewController;
@end
@interface NSWindowController : NSResponder
- (instancetype)initWithWindow:(NSWindow *)window;
- (instancetype)initWithWindowNibName:(NSString *)name;
@property (strong) NSWindow *window;
@property (strong) NSViewController *contentViewController;
- (BOOL)isWindowLoaded;
- (void)loadWindow;
- (void)windowDidLoad;
- (void)showWindow:(id)sender;
- (void)close;
@end

@interface NSColor : NSObject
+ (NSColor *)colorWithCGColor:(CGColorRef)color;
+ (NSColor *)colorWithColorSpace:(NSColorSpace *)space components:(const CGFloat *)components count:(NSInteger)count;
+ (NSColor *)colorWithRed:(CGFloat)red green:(CGFloat)green blue:(CGFloat)blue alpha:(CGFloat)alpha;
+ (NSColor *)colorWithSRGBRed:(CGFloat)red green:(CGFloat)green blue:(CGFloat)blue alpha:(CGFloat)alpha;
+ (NSColor *)colorWithCalibratedRed:(CGFloat)red green:(CGFloat)green blue:(CGFloat)blue alpha:(CGFloat)alpha;
+ (NSColor *)colorWithDeviceRed:(CGFloat)red green:(CGFloat)green blue:(CGFloat)blue alpha:(CGFloat)alpha;
+ (NSColor *)colorWithWhite:(CGFloat)white alpha:(CGFloat)alpha;
+ (NSColor *)clearColor;
+ (NSColor *)blackColor;
+ (NSColor *)whiteColor;
+ (NSColor *)grayColor;
+ (NSColor *)redColor;
+ (NSColor *)greenColor;
+ (NSColor *)blueColor;
+ (NSColor *)yellowColor;
+ (NSColor *)orangeColor;
+ (NSColor *)purpleColor;
+ (NSColor *)systemBlueColor;
+ (NSColor *)systemRedColor;
+ (NSColor *)systemGreenColor;
+ (NSColor *)controlAccentColor;
+ (NSColor *)windowBackgroundColor;
+ (NSColor *)textColor;
+ (NSColor *)labelColor;
+ (NSColor *)secondaryLabelColor;
- (NSColor *)colorWithAlphaComponent:(CGFloat)alpha;
- (NSColor *)colorUsingColorSpace:(NSColorSpace *)space;
- (NSColor *)colorUsingColorSpaceName:(NSColorSpaceName)name;
- (NSColorSpace *)colorSpace;
- (NSColorSpaceName)colorSpaceName;
- (NSInteger)numberOfComponents;
- (void)getRed:(CGFloat *)red green:(CGFloat *)green blue:(CGFloat *)blue alpha:(CGFloat *)alpha;
- (CGFloat)whiteComponent;
- (CGFloat)redComponent;
- (CGFloat)greenComponent;
- (CGFloat)blueComponent;
- (CGFloat)alphaComponent;
- (CGColorRef)CGColor;
- (void)set;
- (void)setFill;
- (void)setStroke;
- (void)drawSwatchInRect:(NSRect)rect;
@end
@interface NSFont : NSObject
+ (NSFont *)fontWithName:(NSString *)name size:(CGFloat)size;
+ (NSFont *)systemFontOfSize:(CGFloat)size;
+ (NSFont *)boldSystemFontOfSize:(CGFloat)size;
+ (CGFloat)systemFontSize;
- (NSString *)fontName;
- (NSString *)familyName;
- (CGFloat)pointSize;
- (CGFloat)ascender;
- (CGFloat)descender;
@end
APPKIT_EXTERN NSAttributedStringKey const NSFontAttributeName;
APPKIT_EXTERN NSAttributedStringKey const NSForegroundColorAttributeName;
APPKIT_EXTERN NSAttributedStringKey const NSBackgroundColorAttributeName;
@interface NSString (NSStringDrawing)
- (NSSize)sizeWithAttributes:(NSDictionary<NSAttributedStringKey, id> *)attributes;
- (void)drawAtPoint:(NSPoint)point withAttributes:(NSDictionary<NSAttributedStringKey, id> *)attributes;
- (void)drawInRect:(NSRect)rect withAttributes:(NSDictionary<NSAttributedStringKey, id> *)attributes;
@end
@interface NSImage : NSObject
+ (NSImage *)imageNamed:(NSString *)name;
+ (NSArray<NSString *> *)imageTypes;
+ (NSArray<NSString *> *)imageUnfilteredTypes;
+ (BOOL)canInitWithPasteboard:(NSPasteboard *)pasteboard;
- (instancetype)initWithPasteboard:(NSPasteboard *)pasteboard;
#if __has_feature(blocks)
+ (NSImage *)imageWithSize:(NSSize)size flipped:(BOOL)flipped drawingHandler:(BOOL (^)(NSRect dst))handler;
#endif
- (instancetype)initWithSize:(NSSize)size;
- (instancetype)initWithData:(NSData *)data;
- (instancetype)initWithCGImage:(CGImageRef)image size:(NSSize)size;
- (instancetype)initWithContentsOfFile:(NSString *)path;
- (instancetype)initWithContentsOfURL:(NSURL *)url;
@property NSSize size;
@property (readonly) NSArray<NSImageRep *> *representations;
- (void)addRepresentation:(NSImageRep *)rep;
- (void)removeRepresentation:(NSImageRep *)rep;
- (CGImageRef)CGImageForProposedRect:(NSRect *)rect context:(NSGraphicsContext *)context
                                hints:(NSDictionary<NSImageHintKey, id> *)hints;
- (void)lockFocus;
- (void)lockFocusFlipped:(BOOL)flipped;
- (void)unlockFocus;
- (BOOL)isTemplate;
- (void)setTemplate:(BOOL)flag;
- (BOOL)isValid;
- (NSData *)TIFFRepresentation;
- (void)drawInRect:(NSRect)rect;
- (void)drawInRect:(NSRect)dst fromRect:(NSRect)src operation:(NSCompositingOperation)operation fraction:(CGFloat)fraction;
- (void)drawInRect:(NSRect)dst fromRect:(NSRect)src operation:(NSCompositingOperation)operation
          fraction:(CGFloat)fraction respectFlipped:(BOOL)flipped hints:(NSDictionary<NSImageHintKey, id> *)hints;
- (void)drawAtPoint:(NSPoint)point fromRect:(NSRect)src operation:(NSCompositingOperation)operation fraction:(CGFloat)fraction;
@end
@interface NSCursor : NSObject
+ (NSCursor *)arrowCursor;
+ (NSCursor *)pointingHandCursor;
+ (NSCursor *)IBeamCursor;
+ (NSCursor *)currentCursor;
+ (void)hide;
+ (void)unhide;
+ (void)pop;
- (void)push;
- (void)set;
@end
@interface NSGraphicsContext : NSObject
+ (NSGraphicsContext *)currentContext;
+ (void)setCurrentContext:(NSGraphicsContext *)context;
+ (NSGraphicsContext *)graphicsContextWithCGContext:(CGContextRef)context flipped:(BOOL)flipped;
+ (NSGraphicsContext *)graphicsContextWithBitmapImageRep:(NSBitmapImageRep *)rep;
+ (void)saveGraphicsState;
+ (void)restoreGraphicsState;
- (CGContextRef)CGContext;
- (BOOL)isFlipped;
- (BOOL)isDrawingToScreen;
- (void)saveGraphicsState;
- (void)restoreGraphicsState;
- (void)flushGraphics;
@property BOOL shouldAntialias;
@property NSImageInterpolation imageInterpolation;
@property NSCompositingOperation compositingOperation;
@property NSPoint patternPhase;
@end
@interface NSBezierPath : NSObject
+ (instancetype)bezierPath;
+ (instancetype)bezierPathWithRect:(NSRect)rect;
+ (instancetype)bezierPathWithOvalInRect:(NSRect)rect;
+ (instancetype)bezierPathWithRoundedRect:(NSRect)rect xRadius:(CGFloat)xRadius yRadius:(CGFloat)yRadius;
@property CGFloat lineWidth;
- (void)moveToPoint:(NSPoint)point;
- (void)lineToPoint:(NSPoint)point;
- (void)closePath;
- (void)fill;
- (void)stroke;
@end

typedef NSString *NSPasteboardType;
typedef NSString *NSPasteboardName;
typedef NSString *NSPasteboardReadingOptionKey;
APPKIT_EXTERN NSPasteboardName const NSPasteboardNameGeneral, NSPasteboardNameDrag;
APPKIT_EXTERN NSPasteboardReadingOptionKey const NSPasteboardURLReadingFileURLsOnlyKey;
APPKIT_EXTERN NSPasteboardReadingOptionKey const NSPasteboardURLReadingContentsConformToTypesKey;
APPKIT_EXTERN NSPasteboardType const NSFilenamesPboardType, NSPasteboardTypeURL;
APPKIT_EXTERN NSPasteboardType const NSPasteboardTypeString;
APPKIT_EXTERN NSPasteboardType const NSPasteboardTypeFileURL;
APPKIT_EXTERN NSPasteboardType const NSPasteboardTypePNG;
APPKIT_EXTERN NSPasteboardType const NSPasteboardTypeTIFF;
@interface NSPasteboardItem : NSObject
- (NSArray<NSPasteboardType> *)types;
- (NSPasteboardType)availableTypeFromArray:(NSArray<NSPasteboardType> *)types;
- (BOOL)setPropertyList:(id)propertyList forType:(NSPasteboardType)type;
- (id)propertyListForType:(NSPasteboardType)type;
- (BOOL)setString:(NSString *)string forType:(NSPasteboardType)type;
- (NSString *)stringForType:(NSPasteboardType)type;
- (BOOL)setData:(NSData *)data forType:(NSPasteboardType)type;
- (NSData *)dataForType:(NSPasteboardType)type;
@end
@interface NSPasteboard : NSObject
+ (NSPasteboard *)generalPasteboard;
+ (NSPasteboard *)pasteboardWithUniqueName;
+ (NSPasteboard *)pasteboardWithName:(NSPasteboardName)name;
- (NSPasteboardName)name;
- (void)releaseGlobally;
- (NSInteger)declareTypes:(NSArray<NSPasteboardType> *)types owner:(id)owner;
- (NSInteger)addTypes:(NSArray<NSPasteboardType> *)types owner:(id)owner;
- (NSPasteboardType)availableTypeFromArray:(NSArray<NSPasteboardType> *)types;
- (NSArray<NSPasteboardItem *> *)pasteboardItems;
- (BOOL)canReadItemWithDataConformingToTypes:(NSArray<NSString *> *)types;
- (BOOL)canReadObjectForClasses:(NSArray<Class> *)classes options:(NSDictionary<NSPasteboardReadingOptionKey, id> *)options;
- (NSArray *)readObjectsForClasses:(NSArray<Class> *)classes options:(NSDictionary<NSPasteboardReadingOptionKey, id> *)options;
- (NSInteger)changeCount;
- (NSInteger)clearContents;
- (NSArray<NSPasteboardType> *)types;
- (BOOL)setString:(NSString *)string forType:(NSPasteboardType)type;
- (NSString *)stringForType:(NSPasteboardType)type;
- (BOOL)setData:(NSData *)data forType:(NSPasteboardType)type;
- (NSData *)dataForType:(NSPasteboardType)type;
- (BOOL)writeObjects:(NSArray *)objects;
- (id)propertyListForType:(NSPasteboardType)type;
@end
@interface NSWorkspace : NSObject
+ (NSWorkspace *)sharedWorkspace;
- (BOOL)openURL:(NSURL *)url;
- (BOOL)openFile:(NSString *)path;
- (NSNotificationCenter *)notificationCenter;
@end
typedef NSInteger NSPaperOrientation;
enum { NSPaperOrientationPortrait = 0, NSPaperOrientationLandscape = 1 };
@interface NSPrintInfo : NSObject
+ (NSPrintInfo *)sharedPrintInfo;
@property NSSize paperSize;
@property NSPaperOrientation orientation;
- (NSRect)imageablePageBounds;
@end

typedef NSUInteger NSAlertStyle;
enum { NSAlertStyleWarning = 0, NSAlertStyleInformational = 1, NSAlertStyleCritical = 2 };
enum { NSAlertFirstButtonReturn = 1000, NSAlertSecondButtonReturn = 1001, NSAlertThirdButtonReturn = 1002 };
@interface NSAlert : NSObject
+ (NSAlert *)alertWithError:(NSError *)error;
@property (copy) NSString *messageText;
@property (copy) NSString *informativeText;
@property NSAlertStyle alertStyle;
@property (strong) NSView *accessoryView;
@property (strong) NSImage *icon;
- (NSButton *)addButtonWithTitle:(NSString *)title;
- (NSArray<NSButton *> *)buttons;
- (NSModalResponse)runModal;
#ifdef __BLOCKS__
- (void)beginSheetModalForWindow:(NSWindow *)window completionHandler:(void (^)(NSModalResponse))handler;
#endif
@end
@interface NSPanel : NSWindow
@property (getter=isFloatingPanel) BOOL floatingPanel;
@end
@interface NSSavePanel : NSPanel
+ (NSSavePanel *)savePanel;
@property (copy) NSString *nameFieldStringValue;
@property (copy) NSString *message;
@property (copy) NSString *prompt;
@property (copy) NSURL *directoryURL;
@property (copy) NSArray<UTType *> *allowedContentTypes;
@property BOOL canCreateDirectories;
@property BOOL showsHiddenFiles;
- (NSURL *)URL;
- (NSModalResponse)runModal;
#ifdef __BLOCKS__
- (void)beginWithCompletionHandler:(void (^)(NSModalResponse))handler;
- (void)beginSheetModalForWindow:(NSWindow *)window completionHandler:(void (^)(NSModalResponse))handler;
#endif
@end
@interface NSOpenPanel : NSSavePanel
+ (NSOpenPanel *)openPanel;
@property BOOL canChooseFiles;
@property BOOL canChooseDirectories;
@property BOOL allowsMultipleSelection;
- (NSArray<NSURL *> *)URLs;
@end

#include "NSLayoutConstraint.h"
#include "NSStackView.h"
#include "NSGridView.h"
#include "NSBox.h"
#include "NSControl.h"
#include "NSCollectionView.h"
#include "NSSplitView.h"
#include "NSDocumentController.h"
#include "NSController.h"
#include "NSTabView.h"
#include "NSSplitViewController.h"
#include "NSToolbar.h"
#endif /* __OBJC__ */
#endif
