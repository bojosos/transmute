#ifndef ALCHEMY_NSCONTROL_H
#define ALCHEMY_NSCONTROL_H
#include "AppKit.h"
#ifdef __OBJC__
/* The arm64 text alignment values differ from the old nib cell flags. */
typedef NSInteger NSTextAlignment;
enum { NSTextAlignmentLeft = 0, NSTextAlignmentCenter = 1, NSTextAlignmentRight = 2,
       NSTextAlignmentJustified = 3, NSTextAlignmentNatural = 4 };
typedef NSUInteger NSControlSize;
enum { NSControlSizeRegular = 0, NSControlSizeSmall = 1, NSControlSizeMini = 2, NSControlSizeLarge = 3 };
typedef NSUInteger NSButtonType;
enum {
    NSButtonTypeMomentaryLight = 0, NSButtonTypePushOnPushOff = 1, NSButtonTypeToggle = 2,
    NSButtonTypeSwitch = 3, NSButtonTypeRadio = 4, NSButtonTypeMomentaryChange = 5,
    NSButtonTypeOnOff = 6, NSButtonTypeMomentaryPushIn = 7, NSButtonTypeAccelerator = 8,
    NSButtonTypeMultiLevelAccelerator = 9, NSSwitchButton = 3, NSRadioButton = 4, NSMomentaryPushInButton = 7
};
typedef NSUInteger NSBezelStyle;
enum {
    NSBezelStyleRounded = 1, NSBezelStyleRegularSquare = 2, NSBezelStyleDisclosure = 5,
    NSBezelStyleShadowlessSquare = 6, NSBezelStyleCircular = 7, NSBezelStyleTexturedSquare = 8,
    NSBezelStyleHelpButton = 9, NSBezelStyleSmallSquare = 10, NSBezelStyleTexturedRounded = 11,
    NSBezelStyleRoundRect = 12, NSBezelStyleRecessed = 13, NSBezelStyleRoundedDisclosure = 14,
    NSBezelStyleInline = 15, NSRoundedBezelStyle = 1
};
typedef NSUInteger NSCellImagePosition;
enum { NSNoImage = 0, NSImageOnly = 1, NSImageLeft = 2, NSImageRight = 3, NSImageBelow = 4,
       NSImageAbove = 5, NSImageOverlaps = 6, NSImageLeading = 7, NSImageTrailing = 8 };
typedef NSUInteger NSImageScaling;
enum { NSImageScaleProportionallyDown = 0, NSImageScaleAxesIndependently = 1,
       NSImageScaleNone = 2, NSImageScaleProportionallyUpOrDown = 3 };

@interface NSCell : NSObject
- (instancetype)initTextCell:(NSString *)text;
- (instancetype)initImageCell:(NSImage *)image;
@property (copy) NSString *stringValue;
@property (strong) NSFont *font;
@property (getter=isEnabled) BOOL enabled;
@property NSTextAlignment alignment;
@property NSControlStateValue state;
- (NSSize)cellSize;
@end
@interface NSActionCell : NSCell
@property (assign) id target;
@property SEL action;
@property NSInteger tag;
@end
@interface NSButtonCell : NSActionCell
@property (copy) NSString *title;
@property NSBezelStyle bezelStyle;
- (void)setButtonType:(NSButtonType)type;
@end
@interface NSTextFieldCell : NSActionCell
@property (copy) NSString *placeholderString;
@property (strong) NSColor *textColor;
@end

@interface NSControl : NSView
@property (assign) id target;
@property SEL action;
@property (getter=isEnabled) BOOL enabled;
@property (getter=isContinuous) BOOL continuous;
@property (copy) NSString *stringValue;
@property (copy) NSAttributedString *attributedStringValue;
@property (copy) id objectValue;
@property int intValue;
@property NSInteger integerValue;
@property float floatValue;
@property double doubleValue;
@property (strong) NSFont *font;
@property NSTextAlignment alignment;
@property NSControlSize controlSize;
@property BOOL usesSingleLineMode;
- (void)setTag:(NSInteger)tag;
- (NSCell *)cell;
- (void)setCell:(NSCell *)cell;
- (BOOL)sendAction:(SEL)action to:(id)target;
- (void)performClick:(id)sender;
- (void)sizeToFit;
- (BOOL)abortEditing;
- (void)validateEditing;
@end

@interface NSButton : NSControl
+ (instancetype)buttonWithTitle:(NSString *)title target:(id)target action:(SEL)action;
+ (instancetype)buttonWithTitle:(NSString *)title image:(NSImage *)image target:(id)target action:(SEL)action;
+ (instancetype)buttonWithImage:(NSImage *)image target:(id)target action:(SEL)action;
+ (instancetype)checkboxWithTitle:(NSString *)title target:(id)target action:(SEL)action;
+ (instancetype)radioButtonWithTitle:(NSString *)title target:(id)target action:(SEL)action;
@property (copy) NSString *title;
@property (copy) NSString *alternateTitle;
@property (copy) NSAttributedString *attributedTitle;
@property (strong) NSImage *image;
@property (strong) NSImage *alternateImage;
@property NSCellImagePosition imagePosition;
@property NSImageScaling imageScaling;
@property NSBezelStyle bezelStyle;
@property (strong) NSColor *bezelColor;
@property (strong) NSColor *contentTintColor;
@property (getter=isBordered) BOOL bordered;
@property (getter=isTransparent) BOOL transparent;
@property BOOL allowsMixedState;
@property NSControlStateValue state;
@property (copy) NSString *keyEquivalent;
@property NSEventModifierFlags keyEquivalentModifierMask;
- (void)setButtonType:(NSButtonType)type;
- (void)setNextState;
- (void)highlight:(BOOL)flag;
@end

@interface NSPopUpButton : NSButton
- (instancetype)initWithFrame:(NSRect)frame pullsDown:(BOOL)flag;
@property BOOL pullsDown;
- (void)addItemWithTitle:(NSString *)title;
- (void)addItemsWithTitles:(NSArray<NSString *> *)titles;
- (void)insertItemWithTitle:(NSString *)title atIndex:(NSInteger)index;
- (void)removeItemAtIndex:(NSInteger)index;
- (void)removeAllItems;
- (NSInteger)numberOfItems;
- (NSMenuItem *)itemAtIndex:(NSInteger)index;
- (NSArray<NSMenuItem *> *)itemArray;
- (NSArray<NSString *> *)itemTitles;
- (void)selectItemAtIndex:(NSInteger)index;
- (void)selectItemWithTitle:(NSString *)title;
- (BOOL)selectItemWithTag:(NSInteger)tag;
- (NSInteger)indexOfSelectedItem;
- (NSMenuItem *)selectedItem;
- (NSString *)titleOfSelectedItem;
@end

APPKIT_EXTERN NSNotificationName const NSControlTextDidChangeNotification;
@protocol NSControlTextEditingDelegate <NSObject>
@optional
- (void)controlTextDidBeginEditing:(NSNotification *)note;
- (void)controlTextDidChange:(NSNotification *)note;
- (void)controlTextDidEndEditing:(NSNotification *)note;
- (BOOL)control:(NSControl *)control textView:(NSTextView *)view doCommandBySelector:(SEL)selector;
@end
@protocol NSTextFieldDelegate <NSControlTextEditingDelegate>
@end
@interface NSTextField : NSControl
+ (instancetype)labelWithString:(NSString *)string;
+ (instancetype)labelWithAttributedString:(NSAttributedString *)string;
+ (instancetype)wrappingLabelWithString:(NSString *)string;
+ (instancetype)textFieldWithString:(NSString *)string;
@property (assign) id delegate;
@property (copy) NSString *placeholderString;
@property (strong) NSColor *textColor;
@property (strong) NSColor *backgroundColor;
@property (getter=isEditable) BOOL editable;
@property (getter=isSelectable) BOOL selectable;
@property (getter=isBordered) BOOL bordered;
@property (getter=isBezeled) BOOL bezeled;
@property BOOL drawsBackground;
@property CGFloat preferredMaxLayoutWidth;
@property NSInteger maximumNumberOfLines;
- (void)selectText:(id)sender;
@end
@interface NSSecureTextField : NSTextField
@end
@interface NSSearchField : NSTextField
@property BOOL sendsWholeSearchString;
@property BOOL sendsSearchStringImmediately;
@property (copy) NSArray<NSString *> *recentSearches;
@end
@interface NSComboBox : NSTextField
- (void)addItemWithObjectValue:(id)value;
- (void)addItemsWithObjectValues:(NSArray *)values;
- (void)removeAllItems;
- (NSInteger)numberOfItems;
- (NSArray *)objectValues;
- (void)selectItemAtIndex:(NSInteger)index;
- (NSInteger)indexOfSelectedItem;
- (id)objectValueOfSelectedItem;
- (void)reloadData;
@end
@interface NSImageView : NSControl
+ (instancetype)imageViewWithImage:(NSImage *)image;
@property (strong) NSImage *image;
@property NSImageScaling imageScaling;
@property (getter=isEditable) BOOL editable;
@end

@interface NSSlider : NSControl
+ (instancetype)sliderWithTarget:(id)target action:(SEL)action;
+ (instancetype)sliderWithValue:(double)value minValue:(double)minValue maxValue:(double)maxValue
                         target:(id)target action:(SEL)action;
@property double minValue;
@property double maxValue;
@property double altIncrementValue;
@property NSInteger numberOfTickMarks;
@property BOOL allowsTickMarkValuesOnly;
@property (getter=isVertical) BOOL vertical;
- (double)tickMarkValueAtIndex:(NSInteger)index;
- (double)closestTickMarkValueToValue:(double)value;
@end
@interface NSStepper : NSControl
@property double minValue;
@property double maxValue;
@property double increment;
@property BOOL valueWraps;
@property BOOL autorepeat;
@end
@interface NSSwitch : NSControl
@property NSControlStateValue state;
@end
typedef NSUInteger NSSegmentSwitchTracking;
enum { NSSegmentSwitchTrackingSelectOne = 0, NSSegmentSwitchTrackingSelectAny = 1,
       NSSegmentSwitchTrackingMomentary = 2, NSSegmentSwitchTrackingMomentaryAccelerator = 3 };
@interface NSSegmentedControl : NSControl
+ (instancetype)segmentedControlWithLabels:(NSArray<NSString *> *)labels trackingMode:(NSSegmentSwitchTracking)mode
                                    target:(id)target action:(SEL)action;
@property NSInteger segmentCount;
@property NSInteger selectedSegment;
@property NSSegmentSwitchTracking trackingMode;
- (void)setLabel:(NSString *)label forSegment:(NSInteger)index;
- (NSString *)labelForSegment:(NSInteger)index;
- (void)setSelected:(BOOL)selected forSegment:(NSInteger)index;
- (BOOL)isSelectedForSegment:(NSInteger)index;
@end
typedef NSUInteger NSProgressIndicatorStyle;
enum { NSProgressIndicatorStyleBar = 0, NSProgressIndicatorStyleSpinning = 1 };
@interface NSProgressIndicator : NSView
@property double minValue;
@property double maxValue;
@property double doubleValue;
@property NSProgressIndicatorStyle style;
@property (getter=isIndeterminate) BOOL indeterminate;
@property (getter=isDisplayedWhenStopped) BOOL displayedWhenStopped;
- (void)incrementBy:(double)amount;
- (void)startAnimation:(id)sender;
- (void)stopAnimation:(id)sender;
@end

@interface NSText : NSView
@property (copy) NSString *string;
@property NSRange selectedRange;
@property (strong) NSFont *font;
@property (strong) NSColor *textColor;
@property (strong) NSColor *backgroundColor;
@property (getter=isEditable) BOOL editable;
@property (getter=isSelectable) BOOL selectable;
@property (getter=isRichText) BOOL richText;
@property (assign) id delegate;
- (void)selectAll:(id)sender;
- (void)copy:(id)sender;
- (void)paste:(id)sender;
- (void)cut:(id)sender;
@end
@interface NSTextView : NSText <NSTextInputClient>
- (void)insertText:(id)text replacementRange:(NSRange)range;
@end

@interface NSClipView : NSView
@property (strong) NSView *documentView;
- (void)scrollToPoint:(NSPoint)point;
@end
@interface NSScrollView : NSView
@property (strong) NSView *documentView;
@property (strong) NSClipView *contentView;
@property BOOL hasVerticalScroller;
@property BOOL hasHorizontalScroller;
@property BOOL autohidesScrollers;
@property NSBorderType borderType;
- (NSSize)contentSize;
- (void)reflectScrolledClipView:(NSClipView *)clipView;
@end

@interface NSTableColumn : NSObject
- (instancetype)initWithIdentifier:(NSUserInterfaceItemIdentifier)identifier;
@property (copy) NSUserInterfaceItemIdentifier identifier;
@property (copy) NSString *title;
@property CGFloat width;
@property CGFloat minWidth;
@property CGFloat maxWidth;
@property (getter=isHidden) BOOL hidden;
@end
@interface NSTableCellView : NSView
@property (strong) id objectValue;
@property (assign) NSTextField *textField;
@property (assign) NSImageView *imageView;
@end
@interface NSTableRowView : NSView
@property (getter=isSelected) BOOL selected;
@property (getter=isEmphasized) BOOL emphasized;
@property (getter=isGroupRowStyle) BOOL groupRowStyle;
@property (strong) NSColor *backgroundColor;
@property (readonly) NSInteger numberOfColumns;
- (NSView *)viewAtColumn:(NSInteger)column;
@end
APPKIT_EXTERN NSNotificationName const NSTableViewSelectionDidChangeNotification;
@class NSTableView;
@protocol NSTableViewDataSource <NSObject>
@optional
- (NSInteger)numberOfRowsInTableView:(NSTableView *)table;
- (id)tableView:(NSTableView *)table objectValueForTableColumn:(NSTableColumn *)column row:(NSInteger)row;
@end
@protocol NSTableViewDelegate <NSObject>
@optional
- (CGFloat)tableView:(NSTableView *)table heightOfRow:(NSInteger)row;
- (NSView *)tableView:(NSTableView *)table viewForTableColumn:(NSTableColumn *)column row:(NSInteger)row;
- (NSTableRowView *)tableView:(NSTableView *)table rowViewForRow:(NSInteger)row;
- (void)tableView:(NSTableView *)table didAddRowView:(NSTableRowView *)view forRow:(NSInteger)row;
- (void)tableView:(NSTableView *)table didRemoveRowView:(NSTableRowView *)view forRow:(NSInteger)row;
- (void)tableViewSelectionDidChange:(NSNotification *)note;
@end
@interface NSTableView : NSControl
@property (assign) id<NSTableViewDelegate> delegate;
@property (assign) id<NSTableViewDataSource> dataSource;
@property CGFloat rowHeight;
@property NSSize intercellSpacing;
@property BOOL allowsMultipleSelection;
@property BOOL usesAlternatingRowBackgroundColors;
@property SEL doubleAction;
@property (readonly) NSInteger clickedRow;
@property (readonly) NSInteger clickedColumn;
@property (readonly) NSInteger numberOfColumns;
@property (readonly) NSInteger numberOfSelectedRows;
- (void)addTableColumn:(NSTableColumn *)column;
- (void)removeTableColumn:(NSTableColumn *)column;
- (void)moveColumn:(NSInteger)oldIndex toColumn:(NSInteger)newIndex;
- (NSArray<NSTableColumn *> *)tableColumns;
- (NSTableColumn *)tableColumnWithIdentifier:(NSUserInterfaceItemIdentifier)identifier;
- (NSInteger)columnWithIdentifier:(NSUserInterfaceItemIdentifier)identifier;
- (NSInteger)numberOfRows;
- (NSInteger)selectedRow;
- (NSIndexSet *)selectedRowIndexes;
- (void)selectRowIndexes:(NSIndexSet *)indexes byExtendingSelection:(BOOL)extend;
- (BOOL)isRowSelected:(NSInteger)row;
- (void)deselectRow:(NSInteger)row;
- (void)deselectAll:(id)sender;
- (void)selectAll:(id)sender;
- (void)scrollRowToVisible:(NSInteger)row;
- (NSRect)rectOfRow:(NSInteger)row;
- (NSRect)rectOfColumn:(NSInteger)column;
- (NSRect)frameOfCellAtColumn:(NSInteger)column row:(NSInteger)row;
- (NSInteger)rowAtPoint:(NSPoint)point;
- (NSInteger)columnAtPoint:(NSPoint)point;
- (NSRange)rowsInRect:(NSRect)rect;
- (NSInteger)rowForView:(NSView *)view;
- (NSInteger)columnForView:(NSView *)view;
- (NSView *)viewAtColumn:(NSInteger)column row:(NSInteger)row makeIfNecessary:(BOOL)create;
- (NSTableRowView *)rowViewAtRow:(NSInteger)row makeIfNecessary:(BOOL)create;
#ifdef __BLOCKS__
- (void)enumerateAvailableRowViewsUsingBlock:(void (^)(NSTableRowView *view, NSInteger row))block;
#endif
- (NSView *)makeViewWithIdentifier:(NSUserInterfaceItemIdentifier)identifier owner:(id)owner;
- (void)reloadData;
@end
#include "NSOutlineView.h"
#include "NSDatePicker.h"
#include "NSLevelIndicator.h"
#endif
#endif
