#ifndef ALCHEMY_GAMECONTROLLER_H
#define ALCHEMY_GAMECONTROLLER_H
/* Project-authored declarations for Alchemy's GameController framework. */
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>

NS_ASSUME_NONNULL_BEGIN

typedef NSString *GCInputElementName;

extern NSNotificationName const GCControllerDidConnectNotification;
extern NSNotificationName const GCControllerDidDisconnectNotification;
extern NSNotificationName const GCControllerDidBecomeCurrentNotification;
extern NSNotificationName const GCControllerDidStopBeingCurrentNotification;
extern NSNotificationName const GCKeyboardDidConnectNotification;
extern NSNotificationName const GCKeyboardDidDisconnectNotification;
extern NSNotificationName const GCMouseDidConnectNotification;
extern NSNotificationName const GCMouseDidDisconnectNotification;

typedef NS_ENUM(NSInteger, GCControllerPlayerIndex) {
    GCControllerPlayerIndexUnset = -1,
    GCControllerPlayerIndex1 = 0,
    GCControllerPlayerIndex2 = 1,
    GCControllerPlayerIndex3 = 2,
    GCControllerPlayerIndex4 = 3
};

typedef NS_ENUM(NSInteger, GCDeviceBatteryState) {
    GCDeviceBatteryStateUnknown = 0,
    GCDeviceBatteryStateDischarging = 1,
    GCDeviceBatteryStateCharging = 2,
    GCDeviceBatteryStateFull = 3
};

typedef NS_ENUM(NSInteger, GCDualSenseAdaptiveTriggerMode) {
    GCDualSenseAdaptiveTriggerModeOff = 0,
    GCDualSenseAdaptiveTriggerModeFeedback = 1,
    GCDualSenseAdaptiveTriggerModeWeapon = 2,
    GCDualSenseAdaptiveTriggerModeVibration = 3,
    GCDualSenseAdaptiveTriggerModeSlopeFeedback = 4
};

typedef NS_ENUM(NSInteger, GCDualSenseAdaptiveTriggerStatus) {
    GCDualSenseAdaptiveTriggerStatusUnknown = -1,
    GCDualSenseAdaptiveTriggerStatusFeedbackNoLoad = 0,
    GCDualSenseAdaptiveTriggerStatusFeedbackLoadApplied = 1,
    GCDualSenseAdaptiveTriggerStatusWeaponReady = 2,
    GCDualSenseAdaptiveTriggerStatusWeaponFiring = 3,
    GCDualSenseAdaptiveTriggerStatusWeaponFired = 4,
    GCDualSenseAdaptiveTriggerStatusVibrationNotVibrating = 5,
    GCDualSenseAdaptiveTriggerStatusVibrationIsVibrating = 6,
    GCDualSenseAdaptiveTriggerStatusSlopeFeedbackReady = 7,
    GCDualSenseAdaptiveTriggerStatusSlopeFeedbackApplyingLoad = 8,
    GCDualSenseAdaptiveTriggerStatusSlopeFeedbackFinished = 9
};

typedef NS_ENUM(NSInteger, GCTouchState) {
    GCTouchStateUp = 0,
    GCTouchStateDown = 1,
    GCTouchStateMoving = 2
};

typedef struct GCAcceleration { double x, y, z; } GCAcceleration;
typedef struct GCRotationRate { double x, y, z; } GCRotationRate;
typedef struct GCQuaternion { double x, y, z, w; } GCQuaternion;

@class GCController, GCExtendedGamepad, GCMicroGamepad, GCDeviceBattery, GCDeviceHaptics, GCDeviceLight, GCMotion;
@class GCControllerButtonInput, GCControllerAxisInput, GCControllerDirectionPad, GCControllerTouchpad;
@class GCDualSenseAdaptiveTrigger, GCPhysicalInputProfile, GCKeyboardInput, GCMouseInput;

@interface GCColor : NSObject <NSCopying>
@property(nonatomic, readonly) float red, green, blue;
- (instancetype)initWithRed:(float)red green:(float)green blue:(float)blue;
@end

@interface GCControllerElement : NSObject
@property(nonatomic, readonly, nullable) GCControllerElement *collection;
@property(nonatomic, readonly, getter=isAnalog) BOOL analog;
@property(nonatomic, readonly) NSSet<NSString *> *aliases;
@property(nonatomic, copy, nullable) NSString *localizedName;
@property(nonatomic, copy, nullable) NSString *sfSymbolsName;
@end

@interface GCControllerAxisInput : GCControllerElement
@property(nonatomic, readonly) float value;
@end

@interface GCControllerButtonInput : GCControllerElement
@property(nonatomic, readonly) float value;
@property(nonatomic, readonly, getter=isPressed) BOOL pressed;
@property(nonatomic, readonly, getter=isTouched) BOOL touched;
@end

@interface GCControllerDirectionPad : GCControllerElement
@property(nonatomic, readonly) GCControllerAxisInput *xAxis;
@property(nonatomic, readonly) GCControllerAxisInput *yAxis;
@property(nonatomic, readonly) GCControllerButtonInput *up;
@property(nonatomic, readonly) GCControllerButtonInput *down;
@property(nonatomic, readonly) GCControllerButtonInput *left;
@property(nonatomic, readonly) GCControllerButtonInput *right;
@end

@interface GCControllerTouchpad : GCControllerElement
@property(nonatomic, readonly) GCControllerButtonInput *button;
@property(nonatomic, readonly) GCControllerDirectionPad *touchSurface;
@property(nonatomic, readonly) GCTouchState touchState;
@property(nonatomic) BOOL reportsAbsoluteTouchSurfaceValues;
@end

@interface GCDualSenseAdaptiveTrigger : GCControllerButtonInput
@property(nonatomic, readonly) GCDualSenseAdaptiveTriggerMode mode;
@property(nonatomic, readonly) GCDualSenseAdaptiveTriggerStatus status;
@property(nonatomic, readonly) float armPosition;
- (void)setModeOff;
- (void)setModeFeedbackWithStartPosition:(float)startPosition resistiveStrength:(float)resistiveStrength;
- (void)setModeWeaponWithStartPosition:(float)startPosition endPosition:(float)endPosition resistiveStrength:(float)resistiveStrength;
- (void)setModeVibrationWithStartPosition:(float)startPosition amplitude:(float)amplitude frequency:(float)frequency;
- (void)setModeSlopeFeedbackWithStartPosition:(float)startPosition endPosition:(float)endPosition startStrength:(float)startStrength endStrength:(float)endStrength;
@end

@interface GCPhysicalInputProfile : NSObject
@property(nonatomic, readonly) NSDictionary<NSString *, GCControllerElement *> *elements;
@property(nonatomic, readonly) NSSet<GCControllerElement *> *allElements;
@property(nonatomic, readonly) double lastEventTimestamp;
- (nullable GCControllerElement *)objectForKeyedSubscript:(NSString *)key;
@end

@interface GCExtendedGamepad : GCPhysicalInputProfile
@property(nonatomic, readonly, nullable) GCController *controller;
@property(nonatomic, readonly) GCControllerDirectionPad *dpad;
@property(nonatomic, readonly) GCControllerDirectionPad *leftThumbstick;
@property(nonatomic, readonly) GCControllerDirectionPad *rightThumbstick;
@property(nonatomic, readonly) GCControllerButtonInput *buttonA;
@property(nonatomic, readonly) GCControllerButtonInput *buttonB;
@property(nonatomic, readonly) GCControllerButtonInput *buttonX;
@property(nonatomic, readonly) GCControllerButtonInput *buttonY;
@property(nonatomic, readonly) GCControllerButtonInput *leftShoulder;
@property(nonatomic, readonly) GCControllerButtonInput *rightShoulder;
@property(nonatomic, readonly) GCControllerButtonInput *leftTrigger;
@property(nonatomic, readonly) GCControllerButtonInput *rightTrigger;
@property(nonatomic, readonly, nullable) GCControllerButtonInput *leftThumbstickButton;
@property(nonatomic, readonly, nullable) GCControllerButtonInput *rightThumbstickButton;
@property(nonatomic, readonly) GCControllerButtonInput *buttonMenu;
@property(nonatomic, readonly, nullable) GCControllerButtonInput *buttonOptions;
@property(nonatomic, readonly, nullable) GCControllerButtonInput *buttonHome;
- (void)setStateFromExtendedGamepad:(GCExtendedGamepad *)extendedGamepad;
@end

@interface GCXboxGamepad : GCExtendedGamepad
@property(nonatomic, readonly, nullable) GCControllerButtonInput *buttonShare;
@property(nonatomic, readonly, nullable) GCControllerButtonInput *paddleButton1;
@property(nonatomic, readonly, nullable) GCControllerButtonInput *paddleButton2;
@property(nonatomic, readonly, nullable) GCControllerButtonInput *paddleButton3;
@property(nonatomic, readonly, nullable) GCControllerButtonInput *paddleButton4;
@end

@interface GCDualShockGamepad : GCExtendedGamepad
@property(nonatomic, readonly, nullable) GCControllerButtonInput *touchpadButton;
@property(nonatomic, readonly) GCControllerDirectionPad *touchpadPrimary;
@property(nonatomic, readonly) GCControllerDirectionPad *touchpadSecondary;
@end

@interface GCDualSenseGamepad : GCExtendedGamepad
@property(nonatomic, readonly) GCControllerButtonInput *touchpadButton;
@property(nonatomic, readonly) GCControllerDirectionPad *touchpadPrimary;
@property(nonatomic, readonly) GCControllerDirectionPad *touchpadSecondary;
@property(nonatomic, readonly) GCDualSenseAdaptiveTrigger *leftTrigger;
@property(nonatomic, readonly) GCDualSenseAdaptiveTrigger *rightTrigger;
@end

@interface GCMicroGamepad : GCPhysicalInputProfile
@property(nonatomic, readonly, nullable) GCController *controller;
@property(nonatomic, readonly) GCControllerDirectionPad *dpad;
@property(nonatomic, readonly) GCControllerButtonInput *buttonA;
@property(nonatomic, readonly) GCControllerButtonInput *buttonX;
@property(nonatomic, readonly) GCControllerButtonInput *buttonMenu;
@property(nonatomic) BOOL reportsAbsoluteDpadValues;
@property(nonatomic) BOOL allowsRotation;
@end

@interface GCDeviceBattery : NSObject
@property(nonatomic, readonly) float batteryLevel;
@property(nonatomic, readonly) GCDeviceBatteryState batteryState;
@end

@interface GCDeviceLight : NSObject
@property(nonatomic, copy) GCColor *color;
@end

@interface GCMotion : NSObject
@property(nonatomic, readonly, nullable) GCController *controller;
@property(nonatomic, readonly) GCAcceleration gravity;
@property(nonatomic, readonly) GCAcceleration userAcceleration;
@property(nonatomic, readonly) GCRotationRate rotationRate;
@property(nonatomic, readonly) GCQuaternion attitude;
@property(nonatomic, readonly) BOOL hasGravityAndUserAcceleration;
@property(nonatomic, readonly) BOOL hasAttitudeAndRotationRate;
@property(nonatomic) BOOL sensorsActive;
@end

@interface GCDeviceHaptics : NSObject
@property(nonatomic, readonly) NSSet<NSString *> *supportedLocalities;
@end

@interface GCController : NSObject
@property(nonatomic, readonly, nullable, copy) NSString *vendorName;
@property(nonatomic, readonly, copy) NSString *productCategory;
@property(nonatomic, readonly, getter=isAttachedToDevice) BOOL attachedToDevice;
@property(nonatomic, readonly, getter=isSnapshot) BOOL snapshot;
@property(nonatomic) GCControllerPlayerIndex playerIndex;
@property(nonatomic, assign) dispatch_queue_t handlerQueue;
@property(nonatomic, readonly, strong) GCPhysicalInputProfile *physicalInputProfile;
@property(nonatomic, readonly, strong, nullable) GCExtendedGamepad *extendedGamepad;
@property(nonatomic, readonly, strong, nullable) GCMicroGamepad *microGamepad;
@property(nonatomic, readonly, strong, nullable) GCDeviceBattery *battery;
@property(nonatomic, readonly, strong, nullable) GCDeviceHaptics *haptics;
@property(nonatomic, readonly, strong, nullable) GCDeviceLight *light;
@property(nonatomic, readonly, strong, nullable) GCMotion *motion;
+ (NSArray<GCController *> *)controllers;
@property(class, atomic, readonly, strong, nullable) GCController *current;
+ (void)startWirelessControllerDiscoveryWithCompletionHandler:(void (^ _Nullable)(void))completionHandler;
+ (void)stopWirelessControllerDiscovery;
- (GCController *)capture;
@end

@interface GCKeyboardInput : GCPhysicalInputProfile
@property(nonatomic, readonly, getter=isAnyKeyPressed) BOOL anyKeyPressed;
@end

@interface GCKeyboard : NSObject
@property(nonatomic, readonly, strong, nullable) GCKeyboardInput *keyboardInput;
@property(class, atomic, readonly, strong, nullable) GCKeyboard *coalescedKeyboard;
@end

@interface GCMouseInput : GCPhysicalInputProfile
@property(nonatomic, readonly) GCControllerButtonInput *leftButton;
@property(nonatomic, readonly, nullable) GCControllerButtonInput *rightButton;
@property(nonatomic, readonly, nullable) GCControllerButtonInput *middleButton;
@end

@interface GCMouse : NSObject
@property(nonatomic, readonly, strong, nullable) GCMouseInput *mouseInput;
@property(class, atomic, readonly, strong, nullable) GCMouse *current;
+ (NSArray<GCMouse *> *)mice;
@end

NS_ASSUME_NONNULL_END
#endif
