#ifndef ALCHEMY_NSXPCCONNECTION_H
#define ALCHEMY_NSXPCCONNECTION_H
#include "Foundation.h"
#ifdef __OBJC__
@class NSXPCConnection, NSXPCListener, Protocol;

typedef NSUInteger NSXPCConnectionOptions;
enum { NSXPCConnectionPrivileged = 1UL << 12 };

@interface NSXPCInterface : NSObject
+ (instancetype)interfaceWithProtocol:(Protocol *)protocol;
@property(retain) Protocol *protocol;
- (void)setClasses:(NSSet *)classes forSelector:(SEL)selector argumentIndex:(NSUInteger)index ofReply:(BOOL)reply;
- (NSSet *)classesForSelector:(SEL)selector argumentIndex:(NSUInteger)index ofReply:(BOOL)reply;
- (void)setInterface:(NSXPCInterface *)interface forSelector:(SEL)selector argumentIndex:(NSUInteger)index ofReply:(BOOL)reply;
- (NSXPCInterface *)interfaceForSelector:(SEL)selector argumentIndex:(NSUInteger)index ofReply:(BOOL)reply;
@end

@interface NSXPCListenerEndpoint : NSObject
@end

@protocol NSXPCListenerDelegate
@optional
- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection;
@end

@interface NSXPCListener : NSObject
+ (instancetype)serviceListener;
+ (instancetype)anonymousListener;
- (instancetype)initWithMachServiceName:(NSString *)name;
@property(assign) id<NSXPCListenerDelegate> delegate;
@property(readonly) NSXPCListenerEndpoint *endpoint;
- (void)resume;
- (void)suspend;
- (void)invalidate;
@end

@protocol NSXPCProxyCreating
- (id)remoteObjectProxy;
#ifdef __BLOCKS__
- (id)remoteObjectProxyWithErrorHandler:(void (^)(NSError *))handler;
- (id)synchronousRemoteObjectProxyWithErrorHandler:(void (^)(NSError *))handler;
#endif
@end

@interface NSXPCConnection : NSObject <NSXPCProxyCreating>
+ (NSXPCConnection *)currentConnection;
- (instancetype)initWithServiceName:(NSString *)name;
- (instancetype)initWithListenerEndpoint:(NSXPCListenerEndpoint *)endpoint;
- (instancetype)initWithMachServiceName:(NSString *)name options:(NSXPCConnectionOptions)options;
@property(readonly) NSString *serviceName;
@property(readonly) NSXPCListenerEndpoint *endpoint;
@property(retain) NSXPCInterface *remoteObjectInterface;
@property(retain) NSXPCInterface *exportedInterface;
@property(retain) id exportedObject;
@property(readonly) int processIdentifier;
@property(readonly) unsigned int effectiveUserIdentifier;
@property(readonly) unsigned int effectiveGroupIdentifier;
@property(readonly) int auditSessionIdentifier;
#ifdef __BLOCKS__
@property(copy) void (^interruptionHandler)(void);
@property(copy) void (^invalidationHandler)(void);
#endif
- (void)resume;
- (void)suspend;
- (void)invalidate;
@end
#endif
#endif
