#pragma once
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>

NS_ASSUME_NONNULL_BEGIN

@class RDPSession;
@class VirtualDisplay;
@class DisplayArrangement;
@class DisplayControl;

/* What a session whose connection dropped leaves behind for its client to come
 * back to: the virtual displays (so windows stay where they are), the record of
 * where the physical displays were, and the keep-awake / privacy-dim state.
 * RDPServer holds it for the reconnect grace period; the same user's next
 * session adopts it, anything else destroys it. */
@interface RDPParkedDisplays : NSObject
@property (nonatomic, readonly) NSString *user;
@property (nonatomic, readonly) NSArray<VirtualDisplay *> *displays;
@property (nonatomic, readonly) DisplayArrangement *arrangement;
@property (nonatomic, readonly, nullable) DisplayControl *displayControl;
- (instancetype)initWithUser:(NSString *)user
                    displays:(NSArray<VirtualDisplay *> *)displays
                 arrangement:(DisplayArrangement *)arrangement
              displayControl:(nullable DisplayControl *)displayControl;
/* Removes the virtual displays, puts the physical ones back and releases the
 * keep-awake / dim state. Blocks while macOS reconfigures. Call at most once,
 * and not after a session adopted this object. */
- (void)destroy;
@end

@protocol RDPSessionDelegate <NSObject>
- (void)sessionDidEnd:(RDPSession *)session error:(nullable NSError *)error;

/* Called (on the session's own queue) once a session has authenticated its
 * client and is about to bring up its virtual display. The delegate (RDPServer)
 * makes this the single active session, superseding any currently-active one:
 * it signals the old session to disconnect and BLOCKS until the old session has
 * released its display, then returns YES so the caller may proceed. Returns NO
 * if this session should abort (e.g. it was itself superseded while waiting, or
 * the server is shutting down). */
- (BOOL)sessionDidAuthenticateAndRequestActivation:(RDPSession *)session;

/* Automatic reconnection (protocol/RDPReconnect.h). All three are called on the
 * session's own queue.
 *
 * issue: a cookie for the session that just became active. NO = reconnection
 *   is off; nothing is sent to the client.
 * user for cookie: checks the cookie a connecting client presented; returns the
 *   user it was issued to, or nil if it is not (or no longer) valid.
 * did end: called once from teardown, before -waitForTeardown: returns.
 *   reconnectable = the connection was lost (or the same user is taking over
 *   from another connection) rather than ended on purpose; `parked` then holds
 *   the session's displays, or is nil if it had none worth keeping. */
- (BOOL)session:(RDPSession *)session issueReconnectCookieForUser:(NSString *)user
        logonId:(uint32_t *)logonId random:(uint8_t *)random16;
- (nullable NSString *)session:(RDPSession *)session
       userForReconnectLogonId:(uint32_t)logonId
                      verifier:(const uint8_t *)verifier16
                  clientRandom:(const uint8_t *)clientRandom32;
- (void)session:(RDPSession *)session didEndReconnectable:(BOOL)reconnectable
         parked:(nullable RDPParkedDisplays *)parked;
@end

typedef NS_ENUM(NSInteger, RDPSessionState) {
    RDPSessionStateConnecting,
    RDPSessionStateNegotiating,
    RDPSessionStateActive,
    RDPSessionStateDisconnecting,
    RDPSessionStateDisconnected,
};

@interface RDPSession : NSObject

@property (nonatomic, readonly) int clientFd;
@property (nonatomic, readonly) RDPSessionState state;
@property (nonatomic, readonly) NSString *clientAddress;
@property (nonatomic, weak, nullable) id<RDPSessionDelegate> delegate;

- (instancetype)initWithFileDescriptor:(int)fd clientAddress:(NSString *)address;
- (void)start;

/* Request that this session disconnect. Sets the state to Disconnecting so the
 * peer run loop exits and teardown runs (releasing the virtual display + display
 * assertions). Safe to call from any thread; returns immediately. */
- (void)disconnect;

/* Like -disconnect, for a session whose own user is taking over from a new
 * connection: its displays are kept (parked) for that connection to adopt. */
- (void)disconnectForHandover;

/* Like -disconnect, for a session a different user is taking over: the client
 * is told another connection replaced it, so it does not reconnect. */
- (void)disconnectSuperseded;

/* Short name of the authenticated account; nil until authenticated. */
@property (atomic, readonly, nullable) NSString *authenticatedUser;
/* Logon id of the reconnect cookie issued to this session; 0 = none. */
@property (atomic, readonly) uint32_t reconnectLogonId;

/* Give the session the displays a dropped session of the same user parked. Call
 * from -sessionDidAuthenticateAndRequestActivation: only (before the session
 * builds its displays). The session owns them from here on. */
- (void)adoptParkedDisplays:(RDPParkedDisplays *)parked;

/* Block the calling thread until this session's teardown has fully completed
 * (virtual display released, peer destroyed). Returns YES if teardown finished
 * within `timeout` seconds, NO on timeout. Used by the takeover path so a new
 * session does not create its virtual display until the superseded one has
 * released the display. MUST NOT be called from the session's own queue (that
 * would deadlock) — call it from the superseding session's queue. */
- (BOOL)waitForTeardown:(NSTimeInterval)timeout;

@end

NS_ASSUME_NONNULL_END
