#import "daemon/RDPSession.h"
#import "daemon/DisplayControl.h"
#import "daemon/Authenticator.h"
#import "daemon/SecurityPolicy.h"
#import "protocol/RDPPeer.h"
#include "protocol/RDPReconnect.h"
#import "display/VirtualDisplay.h"
#import "display/DisplayArrangement.h"
#import "display/ScreenCapture.h"
#import "display/FrameEncoder.h"
#import "display/AVC444Encoder.h"
#import "display/CursorCapture.h"
#import "input/InputInjector.h"
#import "input/KeyboardLayout.h"
#import "input/ClipboardSync.h"
#import "audio/AudioCapture.h"
#import "audio/AudioRedirect.h"
#import <os/lock.h>
#include <stdatomic.h>
#import <unistd.h>
#include <freerdp/freerdp.h>
#define RDP_LOG_COMPONENT "session"
#include "logging/RDPLog.h"

/* H.264 bitrate for a 1080p monitor; other sizes scale with their area. */
static const uint32_t kBitrate1080pKbps = 8000;
/* A window drag sends a burst of layout requests; act once they settle. */
static const uint32_t kLayoutDebounceMs = 350;

static uint32_t bitrate_for(uint32_t w, uint32_t h) {
    double kbps = kBitrate1080pKbps * ((double)w * h) / (1920.0 * 1080.0);
    return (uint32_t)MIN(MAX(kbps, 3000.0), 25000.0);
}

/* One client monitor: the Mac display serving it, its capture and its encoder. */
@interface RDPMonitorPipeline : NSObject
@property (nonatomic, strong) VirtualDisplay *display;
@property (nonatomic, strong) ScreenCapture  *capture;
@property (nonatomic, strong) FrameEncoder   *encoder;
/* Made by the capture handler when the client turns out to take AVC444
 * (RDP_GFX_CODEC=avc444); read by the keyframe and bitrate code. */
@property (atomic, strong) AVC444Encoder *encoder444;
@end
@implementation RDPMonitorPipeline
@end

@implementation RDPParkedDisplays
- (instancetype)initWithUser:(NSString *)user
                    displays:(NSArray<VirtualDisplay *> *)displays
                 arrangement:(DisplayArrangement *)arrangement
              displayControl:(DisplayControl *)displayControl {
    if ((self = [super init])) {
        _user           = [user copy];
        _displays       = [displays copy];
        _arrangement    = arrangement;
        _displayControl = displayControl;
    }
    return self;
}
- (void)destroy {
    [_displayControl stop];
    NSMutableArray<NSNumber *> *virtualIDs = [NSMutableArray array];
    for (VirtualDisplay *vd in _displays) {
        if (vd.isVirtual) [virtualIDs addObject:@(vd.displayID)];
        [vd destroy];
    }
    [_arrangement restoreAfterRemoving:virtualIDs];
}
@end

/* Hands captured audio to the peer until the session invalidates it. Audio
 * starts on its own queue and its IO thread runs on its own schedule, so the
 * peer pointer lives here behind a lock: once teardown has invalidated the sink
 * (before it frees the peer), no buffer can reach a freed peer. */
@interface RDPAudioSink : NSObject
- (instancetype)initWithPeer:(freerdp_peer *)peer;
- (void)sendSamples:(const int16_t *)samples frames:(uint32_t)frames;
- (void)invalidate;
@end

@implementation RDPAudioSink {
    os_unfair_lock _lock;
    freerdp_peer  *_peer;
}
- (instancetype)initWithPeer:(freerdp_peer *)peer {
    if ((self = [super init])) {
        _lock = OS_UNFAIR_LOCK_INIT;
        _peer = peer;
    }
    return self;
}
- (void)sendSamples:(const int16_t *)samples frames:(uint32_t)frames {
    os_unfair_lock_lock(&_lock);
    if (_peer) rdp_peer_send_audio(_peer, samples, frames);
    os_unfair_lock_unlock(&_lock);
}
- (void)invalidate {
    os_unfair_lock_lock(&_lock);
    _peer = NULL;
    os_unfair_lock_unlock(&_lock);
}
@end

@interface RDPSession () {
    /* Guards _pipelines for the keyframe callback, which runs on encoder and
     * run-loop threads; the session queue is the only writer. */
    os_unfair_lock _pipeLock;
    NSArray<RDPMonitorPipeline *> *_pipelines;
    RDPMonitorLayout _layout;          /* what the client is being served */
    dispatch_source_t _rateTimer;      /* adaptive bitrate tick */
    dispatch_queue_t  _rateQueue;
    uint32_t _rateScale;               /* permille of bitrate_for(); session queue */
    /* Reconnection. Session queue only, except _handover (any thread). */
    _Atomic bool _handover;            /* ended so the same user's new connection takes over */
    /* RDPCloseReason to give the client when the server ends the session; 0 =
     * none (the client left, or the daemon is stopping). Any thread. */
    _Atomic uint32_t _closeReason;
    BOOL _relMouseSeen;                /* logged once per session */
    BOOL _connectionLost;              /* the peer loop ended on a dead connection */
    BOOL _mediaStarted;                /* displays, capture and input are up */
    RDPParkedDisplays *_adopted;       /* a dropped session's displays, until startMedia */
}
@property (nonatomic, assign) int fd;
@property (nonatomic, assign) RDPSessionState sessionState;
@property (nonatomic, strong) NSString *address;
@property (nonatomic, assign) freerdp_peer *peer;
@property (nonatomic, strong) DisplayArrangement *arrangement;
@property (nonatomic, strong) DisplayControl  *displayControl;
@property (nonatomic, strong) InputInjector   *injector;
@property (nonatomic, strong) KeyboardLayoutSwitcher *keyboardLayout;
@property (nonatomic, strong) ClipboardSync   *clipboard;
@property (nonatomic, strong) AudioCapture    *audio;
@property (nonatomic, strong) RDPAudioSink    *audioSink;
@property (nonatomic, strong) dispatch_queue_t audioQueue;   /* audio start/stop */
@property (nonatomic, strong) CursorCapture   *cursor;
@property (nonatomic, strong) dispatch_queue_t sessionQueue;
/* Signaled exactly once when teardown completes; lets the takeover path wait
 * for this session's display to be released without touching the main queue. */
@property (nonatomic, strong) dispatch_semaphore_t teardownSem;
/* Set once this session has authenticated + become the active session, so we
 * skip re-authenticating / re-activating on a subsequent Activate (mstsc may
 * re-activate on a resize). Guarded by the serial session queue. */
@property (nonatomic, assign) BOOL activated;
/* Per-connection security state: negotiated protocol, auth result, lockout /
 * idle bookkeeping, audit trail (daemon/SecurityPolicy.m). */
@property (nonatomic, strong) SecurityConnection *sec;
@property (atomic, copy, readwrite, nullable) NSString *authenticatedUser;
@property (atomic, assign, readwrite) uint32_t reconnectLogonId;
@end

@implementation RDPSession

- (instancetype)initWithFileDescriptor:(int)fd clientAddress:(NSString *)address {
    if ((self = [super init])) {
        _fd             = fd;
        _address        = [address copy];
        _sessionState   = RDPSessionStateConnecting;
        _sessionQueue   = dispatch_queue_create("com.macosrdp.session",
                                                DISPATCH_QUEUE_SERIAL);
        _teardownSem    = dispatch_semaphore_create(0);
        _pipeLock       = OS_UNFAIR_LOCK_INIT;
        _pipelines      = @[];
    }
    return self;
}

- (NSArray<RDPMonitorPipeline *> *)pipelineSnapshot {
    os_unfair_lock_lock(&_pipeLock);
    NSArray<RDPMonitorPipeline *> *p = _pipelines;
    os_unfair_lock_unlock(&_pipeLock);
    return p;
}

- (void)publishPipelines:(NSArray<RDPMonitorPipeline *> *)pipelines {
    NSArray<RDPMonitorPipeline *> *copy = [pipelines copy], *old;
    os_unfair_lock_lock(&_pipeLock);
    old = _pipelines;
    _pipelines = copy;
    os_unfair_lock_unlock(&_pipeLock);
    (void)old;   /* the previous pipelines are released at scope exit, unlocked */
}

- (int)clientFd             { return _fd; }
- (RDPSessionState)state    { return _sessionState; }
- (NSString *)clientAddress { return _address; }

- (void)start {
    rdp_info("starting session for %s", _address.UTF8String);
    dispatch_async(_sessionQueue, ^{ [self setupAndRun]; });
}

- (void)setupAndRun {
    rdp_verbose("creating RDP peer for fd=%d", _fd);
    _sec = [[SecurityConnection alloc] initWithAddress:_address];
    RDPPeerCallbacks cb = {
        .onLogon     = rdp_on_logon,
        .onKeyboard  = rdp_on_keyboard,
        .onUnicodeKeyboard = rdp_on_unicode_keyboard,
        .onMouse     = rdp_on_mouse,
        .onMouseEx   = rdp_on_mouse_ex,
        .onRelMouse  = rdp_on_rel_mouse,
        .onSynchronize = rdp_on_synchronize,
        .onReady     = rdp_on_ready,
        .onKeyframeRequest = rdp_on_keyframe_request,
        .userdata    = (__bridge void *)self,
    };

    int nlaMode = 0;
    NSString *samPath = nil;
    [_sec getNlaMode:&nlaMode samPath:&samPath];   /* NLA offer (auto/require/off) */
    cb.security.nlaMode = nlaMode;
    cb.security.samPath = samPath.UTF8String;

    _peer = rdp_peer_create(_fd, &cb);
    if (!_peer) {
        _fd = -1;   /* rdp_peer_create closes the socket when it fails */
        rdp_error("rdp_peer_create failed for %s", _address.UTF8String);
        [self endWithError:[NSError errorWithDomain:@"RDPError" code:1
                            userInfo:@{NSLocalizedDescriptionKey: @"peer_create failed"}]];
        return;
    }

    _sessionState = RDPSessionStateNegotiating;
    rdp_verbose("RDP negotiation started with %s", _address.UTF8String);

    /* Negotiation watchdog: if the client doesn't complete RDP activation within
     * kNegotiationTimeoutSecs, drop the connection. Without this, a half-open or
     * stalled TLS handshake holds the peer for FreeRDP's full 2-minute read timeout,
     * making every reconnect attempt appear dead to the user. */
    static const NSTimeInterval kNegotiationTimeoutSecs = 20.0;
    NSDate *negoDeadline = [NSDate dateWithTimeIntervalSinceNow:kNegotiationTimeoutSecs];

    uint32_t lastAudioRate = 0;
    while (_sessionState != RDPSessionStateDisconnecting &&
           _sessionState != RDPSessionStateDisconnected) {
        if (!rdp_peer_run_once(_peer)) {
            _connectionLost = rdp_peer_connection_lost(_peer) ? YES : NO;
            rdp_verbose("peer loop ended for %s (%s)", _address.UTF8String,
                        _connectionLost ? "connection lost" : "closed by the client");
            break;
        }
        /* Abort if still negotiating past the deadline. */
        if (_sessionState == RDPSessionStateNegotiating &&
            [[NSDate date] compare:negoDeadline] == NSOrderedDescending) {
            rdp_info("negotiation timeout (%gs) for %s — dropping stale connection",
                     kNegotiationTimeoutSecs, _address.UTF8String);
            _sec.endReason = @"negotiation timeout";
            break;
        }
        /* Idle timeout (RDP_IDLE_TIMEOUT_MIN): no keyboard/mouse input for too long. */
        if (_sessionState == RDPSessionStateActive && [_sec idleTimeoutExceeded]) {
            rdp_info("idle timeout (%d min without input) — disconnecting %s",
                     (int)([SecurityPolicy idleTimeoutSeconds] / 60), _address.UTF8String);
            _sec.endReason = @"idle timeout";
            atomic_store(&_closeReason, RDPCloseIdleTimeout);
            break;
        }
        /* The client resized its window or changed monitors (MS-RDPEDISP). */
        if (_sessionState == RDPSessionStateActive) {
            RDPMonitorLayout req;
            if (rdp_peer_take_pending_layout(_peer, &req, kLayoutDebounceMs)) {
                rdp_info("client requested a new layout: %u monitor(s), desktop %ux%u",
                         req.count, req.desktopWidth, req.desktopHeight);
                [self applyLayout:&req];
            }
        }
        /* rdpsnd format negotiation completes asynchronously (Activated callback)
         * AFTER audio capture starts. The client plays our PCM at the rate IT
         * selected — rdpsnd does not resample — so the tap must be resampled to
         * that exact rate or the audio is pitch-shifted. Poll the negotiated rate
         * and push it to AudioCapture once known/changed. Cheap; the setter
         * no-ops when unchanged. */
        if (_audio) {
            uint32_t rate = rdp_peer_get_audio_rate(_peer);
            if (rate && rate != lastAudioRate) {
                _audio.outputSampleRate = rate;
                rdp_info("audio playback rate negotiated: %u Hz — "
                         "tap resampled to match (no pitch shift)", (unsigned)rate);
                lastAudioRate = rate;
            }
        }
    }

    uint32_t selProto = _peer ? freerdp_settings_get_uint32(_peer->context->settings,
                                                            FreeRDP_SelectedProtocol) : 0;
    [_sec finishWithSelectedProtocol:selProto
                         serverEnded:(_sessionState == RDPSessionStateDisconnecting)];
    /* Ended by the server for a reason the client should know (and must not
     * mistake for a network drop it reconnects from): say so, then close. */
    uint32_t closeReason = atomic_load(&_closeReason);
    if (closeReason && _peer && !_connectionLost)
        rdp_peer_close(_peer, (RDPCloseReason)closeReason);
    [self teardown];
}

/* FreeRDP Logon hook → SecurityConnection (negotiated protocol; for NLA also the
 * CredSSP-delegated credentials). A rejection marks the session Disconnecting so
 * the peer loop exits before the MCS/capability exchange proceeds. */
static bool rdp_on_logon(void *ud, bool nla, uint32_t proto, const char *user,
                         const char *domain, const char *password) {
    RDPSession *self = (__bridge RDPSession *)ud;
    BOOL ok = [self.sec handleLogonNla:nla ? YES : NO
                      selectedProtocol:proto
                                  user:user ? [NSString stringWithUTF8String:user] : nil
                                domain:domain ? [NSString stringWithUTF8String:domain] : nil
                              password:password ? [NSString stringWithUTF8String:password] : nil];
    if (!ok) self->_sessionState = RDPSessionStateDisconnecting;
    return ok;
}

static void rdp_on_ready(void *ud, uint32_t w, uint32_t h, uint32_t depth) {
    RDPSession *self = (__bridge RDPSession *)ud;
    rdp_info("client activated: %ux%u @%ubpp", w, h, depth);
    /* Called from peer_activate INSIDE the peer loop, which already runs on the
     * serial sessionQueue. dispatch_async back onto that same queue would starve
     * this behind the blocking loop — it would only run after the loop exits and
     * teardown has freed _peer (use-after-free crash), and media would never be
     * set up during a live session. Run it inline: the peer is alive here. */
    [self activateSession];
}

static void rdp_on_keyboard(void *ud, uint16_t flags, uint16_t code) {
    RDPSession *self = (__bridge RDPSession *)ud;
    [self.sec noteInput];
    rdp_debug("key flags=0x%04x code=0x%02x", flags, code);
    [self.injector injectKeyEvent:flags scanCode:code];
}

static void rdp_on_unicode_keyboard(void *ud, uint16_t flags, uint16_t code) {
    RDPSession *self = (__bridge RDPSession *)ud;
    [self.sec noteInput];
    rdp_debug("unicode key flags=0x%04x code=U+%04X", flags, code);
    [self.injector injectUnicodeKeyEvent:flags code:code];
}

static void rdp_on_mouse(void *ud, uint16_t flags, uint16_t x, uint16_t y) {
    RDPSession *self = (__bridge RDPSession *)ud;
    [self.sec noteInput];
    rdp_debug("mouse flags=0x%04x x=%u y=%u", flags, x, y);
    if (flags & (RDP_PTR_WHEEL | RDP_PTR_HWHEEL))
        [self.injector injectMouseWheelEvent:flags x:x y:y];
    else
        [self.injector injectMouseEvent:flags x:x y:y];
}

static void rdp_on_mouse_ex(void *ud, uint16_t flags, uint16_t x, uint16_t y) {
    RDPSession *self = (__bridge RDPSession *)ud;
    [self.sec noteInput];
    rdp_debug("mouse_ex flags=0x%04x x=%u y=%u", flags, x, y);
    [self.injector injectMouseExEvent:flags x:x y:y];
}

static void rdp_on_rel_mouse(void *ud, uint16_t flags, int16_t dx, int16_t dy) {
    RDPSession *self = (__bridge RDPSession *)ud;
    [self.sec noteInput];
    if (!self->_relMouseSeen) {
        self->_relMouseSeen = YES;
        rdp_info("mouse: the client is sending relative movement");
    }
    rdp_debug("rel mouse flags=0x%04x dx=%d dy=%d", flags, dx, dy);
    [self.injector injectRelMouseEvent:flags dx:dx dy:dy];
}

static void rdp_on_synchronize(void *ud, uint32_t flags) {
    RDPSession *self = (__bridge RDPSession *)ud;
    rdp_debug("sync flags=0x%x", flags);
    [self.injector synchronizeLockKeys:flags];
}

/* Runs with xportLock held, on the run loop or an encoder thread: only flags. */
static void rdp_on_keyframe_request(void *ud, int32_t monitorIndex) {
    RDPSession *self = (__bridge RDPSession *)ud;
    NSArray<RDPMonitorPipeline *> *pipes = [self pipelineSnapshot];
    rdp_debug("keyframe requested for monitor %d", monitorIndex);
    if (monitorIndex < 0) {
        for (RDPMonitorPipeline *p in pipes) { [p.encoder forceKeyframe]; [p.encoder444 forceKeyframe]; }
    } else if ((NSUInteger)monitorIndex < pipes.count) {
        [pipes[(NSUInteger)monitorIndex].encoder forceKeyframe];
        [pipes[(NSUInteger)monitorIndex].encoder444 forceKeyframe];
    }
}

- (void)activateSession {
    /* mstsc can re-activate (e.g. on a client-side resize). We only authenticate
     * and bring the display up once — re-entry after we're active is a no-op. */
    if (_activated || _sessionState == RDPSessionStateActive) {
        rdp_verbose("re-activation ignored (session already active) for %s",
                    _address.UTF8String);
        return;
    }
    if (![self authenticateClient]) return;
    if (![self claimActiveSession]) return;
    [self startMedia];
}

/* Validate the client's credentials. Returns NO (and marks the session
 * Disconnecting) when the client must be rejected. */
- (BOOL)authenticateClient {
    /* ── Authenticate BEFORE creating any virtual display ─────────────────────
     * Credentials arrived in the RDP logon (peer_activate captured them). Validate
     * against the local macOS account. Fail-closed: bad/missing creds → tear the
     * connection down. This runs inline on the serial session queue (inside the
     * peer loop), so a synchronous check is safe. NEVER log the password. */
    const char *cuser = NULL, *cpass = NULL, *cdomain = NULL;
    rdp_peer_get_credentials(_peer, &cuser, &cpass, &cdomain);
    NSString *user   = cuser   ? [NSString stringWithUTF8String:cuser]   : nil;
    NSString *pass   = cpass   ? [NSString stringWithUTF8String:cpass]   : nil;
    NSString *domain = cdomain ? [NSString stringWithUTF8String:cdomain] : nil;

    /* Automatic reconnection: a client whose connection dropped presents the
     * cookie its session was given instead of making the user type the password
     * again. (An NLA client has already authenticated through CredSSP.) A cookie
     * that is not accepted is not an error — the password decides. */
    uint32_t arcId = 0;
    uint8_t arcVerifier[16], arcRandom[32];
    id<RDPSessionDelegate> delegate = self.delegate;
    if (!_sec.authenticated && rdp_reconnect_grace_seconds() > 0 &&
        rdp_peer_get_reconnect_cookie(_peer, &arcId, arcVerifier, arcRandom) &&
        [delegate respondsToSelector:@selector(session:userForReconnectLogonId:verifier:clientRandom:)]) {
        NSString *arcUser = [delegate session:self userForReconnectLogonId:arcId
                                     verifier:arcVerifier clientRandom:arcRandom];
        if (arcUser) {
            rdp_info("reconnect: cookie accepted from %s (logon id %u, user='%s')",
                     _address.UTF8String, arcId, arcUser.UTF8String);
            if ([_sec authenticateByReconnectCookieForUser:arcUser]) {
                [_sec markActive];
                self.authenticatedUser = _sec.user;
                return YES;
            }
        } else {
            rdp_info("reconnect: cookie from %s is not valid (expired or already used) — "
                     "checking the logon credentials instead", _address.UTF8String);
        }
    }

    /* NLA connections were already verified in the Logon hook (CredSSP delivered
     * the cleartext password; it was re-checked against OpenDirectory there), so
     * the Client Info PDU carries nothing to prompt for. TLS connections are
     * verified here, with lockout, allowed-user and audit handling inside
     * SecurityConnection. */
    if (![_sec authenticateWithUser:user password:pass domain:domain]) {
        rdp_error("authentication FAILED for %s (user='%s') — rejecting connection",
                  _address.UTF8String, user.length ? user.UTF8String : "(none)");
        /* Told to the client so it shows "denied" instead of retrying the same
         * password (each retry counts towards the lockout). */
        atomic_store(&_closeReason, [_sec.endReason isEqualToString:@"user not allowed"]
                                        ? RDPCloseNotAllowed : RDPCloseDenied);
        _sessionState = RDPSessionStateDisconnecting;
        return NO;  /* peer loop sees Disconnecting and exits → teardown, no display */
    }
    [_sec markActive];
    self.authenticatedUser = _sec.user;
    return YES;
}

/* Become the single active session, superseding any other. Returns NO (and
 * marks the session Disconnecting) if activation was refused. */
- (BOOL)claimActiveSession {
    /* ── Become the single active session (takeover) ──────────────────────────
     * Ask the server to make us active. It signals any currently-active session
     * to disconnect and BLOCKS here until that old session has released its
     * virtual display, so we never have two virtual displays / two main displays
     * fighting. If it returns NO we were superseded (or the server is stopping)
     * and must abort. */
    if ([self.delegate respondsToSelector:@selector(sessionDidAuthenticateAndRequestActivation:)]) {
        if (![self.delegate sessionDidAuthenticateAndRequestActivation:self]) {
            rdp_info("activation refused for %s — aborting session", _address.UTF8String);
            atomic_store(&_closeReason, RDPCloseOtherConnection);
            _sessionState = RDPSessionStateDisconnecting;
            return NO;
        }
    }
    _activated = YES;
    return YES;
}

/* Bring up the displays, capture, encoders, input, clipboard, audio and cursor
 * streaming for an authenticated, active session. */
- (void)startMedia {
    RDPMonitorLayout layout;
    rdp_peer_get_client_layout(_peer, &layout);
    rdp_info("client layout: %u monitor(s), desktop %ux%u, for %s", layout.count,
             layout.desktopWidth, layout.desktopHeight, _address.UTF8String);

    /* Reconnection: take over the displays a dropped session of this user left
     * (RDPServer handed them over in claimActiveSession). applyLayout resizes
     * them in place, so windows stay where they were. Its DisplayArrangement
     * comes along too: it is the one that knows where the physical displays
     * were before any session moved them. */
    RDPParkedDisplays *adopted = _adopted;
    _adopted = nil;
    if (adopted) {
        NSMutableArray<RDPMonitorPipeline *> *seed = [NSMutableArray array];
        for (VirtualDisplay *vd in adopted.displays) {
            RDPMonitorPipeline *p = [RDPMonitorPipeline new];
            p.display = vd;
            [seed addObject:p];
        }
        [self publishPipelines:seed];
        _arrangement    = adopted.arrangement;
        _displayControl = adopted.displayControl;
        rdp_info("reconnect: %s resumes on %lu kept display(s)", _address.UTF8String,
                 (unsigned long)seed.count);
    } else {
        _arrangement = [[DisplayArrangement alloc] init];   /* remembers physical displays */
    }
    _injector = [[InputInjector alloc] initWithDisplayID:CGMainDisplayID()
                                             sourceWidth:layout.desktopWidth
                                            sourceHeight:layout.desktopHeight];
    if (![self applyLayout:&layout]) {
        rdp_error("no display could be set up for %s — disconnecting", _address.UTF8String);
        _sessionState = RDPSessionStateDisconnecting;
        return;
    }

    /* Scan codes are key positions: select the Mac layout that matches the
     * client's, as a Windows host loads the client's layout for the session. */
    _keyboardLayout = [[KeyboardLayoutSwitcher alloc] init];
    [_keyboardLayout applyClientLayout:rdp_peer_get_keyboard_layout(_peer)];

    /* Wake the Mac + keep it awake for the whole session (replaces caffeinate),
     * and privacy-dim the BUILT-IN panel (brightness -> 0) so a bystander can't
     * watch the remote session. The session's virtual displays are never dimmed.
     * RDP_SHARED_MODE=1 skips dimming. */
    if (!_displayControl) {   /* a resumed session keeps the one it adopted */
        _displayControl = [[DisplayControl alloc]
            initWithVirtualDisplayID:[self primaryDisplayID]];
        [_displayControl start];
    }

    __weak typeof(self) weak = self;
    /* Clipboard: the protocol engine lives in the peer; ClipboardSync is the
     * NSPasteboard side. No clipboard channel (client without cliprdr) -> none. */
    RDPClipboard *clip = rdp_peer_get_clipboard(_peer);
    if (clip) {
        _clipboard = [[ClipboardSync alloc] initWithClipboard:clip];
        rdp_clip_release(clip);      /* ClipboardSync holds its own reference */
        [_clipboard start];
    }

    /* Only start audio capture if the client actually declared audio support.
       Saves a CoreAudio IO proc registration for clients that don't want audio. */
    BOOL clientWantsAudio = freerdp_settings_get_bool(
        _peer->context->settings, FreeRDP_AudioPlayback);
    if (clientWantsAudio) {
        AudioCapture *audio = [[AudioCapture alloc] init];
        RDPAudioSink *sink = [[RDPAudioSink alloc] initWithPeer:_peer];
        audio.captureBlock = ^(const int16_t *samples, uint32_t frameCount) {
            /* No per-buffer logging here: buffers arrive ~100x/sec and flooded the
             * log. AudioCapture itself logs a throttled frame total. */
            [sink sendSamples:samples frames:frameCount];
        };
        _audio = audio;
        _audioSink = sink;
        /* Started off this thread, which is the protocol loop: the first start
         * can block for as long as macOS shows its audio-capture prompt (36 s
         * in one mstsc test), and the picture, resize and sound channels all
         * waited behind it. */
        _audioQueue = dispatch_queue_create("com.macos-rdp.audio", DISPATCH_QUEUE_SERIAL);
        dispatch_async(_audioQueue, ^{
            NSError *audioErr = nil;
            if (![audio startWithError:&audioErr])
                rdp_info("audio capture unavailable: %s",
                         audioErr.localizedDescription.UTF8String);
        });
    } else {
        rdp_verbose("client did not request audio — capture skipped");
    }

    _sessionState = RDPSessionStateActive;
    rdp_info("session active for %s", _address.UTF8String);

    /* What a Windows host sends after logon. mstsc resizes the session to its
     * window (dynamic resolution, full screen) only after it has this. */
    rdp_peer_send_logon_info(_peer);
    _mediaStarted = YES;

    /* And the cookie that lets this client come back without a password prompt
     * if its connection drops (a Windows host sends one after every logon). */
    id<RDPSessionDelegate> delegate = self.delegate;
    NSString *arcUser = self.authenticatedUser;
    if (arcUser.length && rdp_reconnect_grace_seconds() > 0 &&
        [delegate respondsToSelector:@selector(session:issueReconnectCookieForUser:logonId:random:)]) {
        uint32_t arcId = 0;
        uint8_t arcRandom[16];
        if ([delegate session:self issueReconnectCookieForUser:arcUser
                      logonId:&arcId random:arcRandom]) {
            /* Kept even if the client can't take a cookie: teardown revokes by id. */
            self.reconnectLogonId = arcId;
            rdp_peer_send_reconnect_cookie(_peer, arcId, arcRandom);
        }
        memset_s(arcRandom, sizeof(arcRandom), 0, sizeof(arcRandom));
    }

    /* Advertise a client-side system cursor first so the very first pointer the
     * client gets is valid (and the cursor is smooth, decoupled from the video
     * frame rate) before the real shapes start streaming. */
    rdp_peer_send_default_cursor(_peer);

    /* Stream the REAL Mac cursor shapes (I-beam, resize, hand, …) as RDP
     * color-pointer PDUs. Default ON; opt OUT with RDP_CURSOR_SHAPES=0, which
     * falls back to the client-side SYSPTR_DEFAULT arrow advertised above.
     *
     * This was default-off while the pointer was encoded 32bpp/alpha, which
     * mstsc renders invisible. rdp_peer_send_cursor_shape now emits a 24bpp BGR
     * XOR + 1bpp AND mask, which mstsc renders reliably, so the gate no longer
     * has anything to protect against. */
    const char *curShapes = getenv("RDP_CURSOR_SHAPES");
    if (!curShapes || strcmp(curShapes, "0") != 0) {
        _cursor = [[CursorCapture alloc] init];
        _cursor.pixelsPerPoint = [self primaryPixelsPerPoint];
        _cursor.maxDimension = rdp_peer_max_pointer_dim(_peer);
        _cursor.handler = ^(const uint8_t *bgra, uint32_t cw, uint32_t ch,
                            uint16_t hotX, uint16_t hotY) {
            rdp_peer_send_cursor_shape(weak.peer, bgra, cw, ch, hotX, hotY);
        };
        [_cursor start];
        rdp_info("cursor-shape streaming ON (default) — real Mac cursor shapes, "
                 "24bpp; set RDP_CURSOR_SHAPES=0 to fall back to the system arrow");
    } else {
        rdp_info("cursor-shape streaming OFF (RDP_CURSOR_SHAPES=0) — client draws "
                 "the system arrow");
    }
}

/* Pixels per point of the display the remote user mainly sees (2 on HiDPI),
 * so the pointer is drawn at the desktop's scale. */
- (double)primaryPixelsPerPoint {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode([self primaryDisplayID]);
    if (!mode) return 1.0;
    size_t px = CGDisplayModeGetPixelWidth(mode), pt = CGDisplayModeGetWidth(mode);
    CGDisplayModeRelease(mode);
    return (px && pt) ? (double)px / (double)pt : 1.0;
}

- (CGDirectDisplayID)primaryDisplayID {
    NSArray<RDPMonitorPipeline *> *pipes = [self pipelineSnapshot];
    for (NSUInteger i = 0; i < pipes.count && i < _layout.count; i++)
        if (_layout.monitors[i].primary) return pipes[i].display.displayID;
    return pipes.firstObject ? pipes.firstObject.display.displayID : CGMainDisplayID();
}

/* Serves `requested` to the client: one Mac display per monitor (resized in
 * place where possible), arranged like the client's monitors, then ResetGraphics
 * + new surfaces on the client, then fresh capture + encoder per monitor.
 * Session queue only. Returns NO if no display at all could be provided. */
- (BOOL)applyLayout:(const RDPMonitorLayout *)requested {
    RDPMonitorLayout layout = *requested;
    if (!rdp_layout_normalize(&layout)) return NO;
    NSArray<RDPMonitorPipeline *> *old = [self pipelineSnapshot];

    /* Quiesce: no new frames, then flush the encoders (their last frames still
     * belong to the current surfaces, which exist until rdp_peer_set_layout). */
    for (RDPMonitorPipeline *p in old) [p.capture stop];
    for (RDPMonitorPipeline *p in old) { [p.encoder stop]; [p.encoder444 stop]; }

    NSMutableArray<VirtualDisplay *> *displays = [NSMutableArray array];
    BOOL allVirtual = YES;
    for (uint32_t i = 0; i < layout.count; i++) {
        const RDPMonitor *m = &layout.monitors[i];
        VirtualDisplay *vd = i < old.count ? old[i].display
                                           : [[VirtualDisplay alloc] initWithSerial:i + 1];
        [vd configureWidth:m->width height:m->height scalePercent:m->scale
           physicalWidthMm:m->physicalWidthMm physicalHeightMm:m->physicalHeightMm];
        [displays addObject:vd];
        if (!vd.isVirtual) { allVirtual = NO; break; }
    }
    for (NSUInteger i = layout.count; i < old.count; i++) [old[i].display destroy];

    if (!allVirtual) {
        /* No virtual displays on this Mac: serve the client's primary monitor
         * only, from the main display (letterboxed). */
        for (VirtualDisplay *vd in displays) [vd destroy];
        RDPMonitor primary = layout.monitors[0];
        for (uint32_t i = 0; i < layout.count; i++)
            if (layout.monitors[i].primary) primary = layout.monitors[i];
        primary.x = primary.y = 0;
        layout.count = 1;
        layout.monitors[0] = primary;
        rdp_layout_normalize(&layout);
        VirtualDisplay *fallback = displays.firstObject ?: [[VirtualDisplay alloc] initWithSerial:1];
        if (![fallback configureWidth:primary.width height:primary.height scalePercent:100
                      physicalWidthMm:0 physicalHeightMm:0])
            return NO;
        displays = [NSMutableArray arrayWithObject:fallback];
        allVirtual = fallback.isVirtual;
    }

    NSMutableArray<NSNumber *> *ids = [NSMutableArray array];
    CGSize pointSizes[RDP_MAX_MONITORS];
    for (VirtualDisplay *vd in displays) {
        pointSizes[ids.count] = CGSizeMake(vd.pointsWide, vd.pointsHigh);
        [ids addObject:@(vd.displayID)];
    }
    if (allVirtual) [_arrangement arrangeDisplays:ids pointSizes:pointSizes layout:&layout];

    /* Client side: ResetGraphics + one surface per monitor. Frames must carry the
     * returned epoch; anything encoded for the previous layout is dropped. */
    uint32_t epoch = rdp_peer_set_layout(_peer, &layout);
    _layout = layout;

    __weak typeof(self) weak = self;
    NSMutableArray<RDPMonitorPipeline *> *pipes = [NSMutableArray array];
    for (uint32_t i = 0; i < layout.count; i++) {
        const RDPMonitor *m = &layout.monitors[i];
        uint32_t fw = m->width, fh = m->height, idx = i;
        RDPMonitorPipeline *p = [RDPMonitorPipeline new];
        p.display = displays[i];

        p.encoder = [[FrameEncoder alloc] initWithWidth:fw height:fh
                                                bitrate:bitrate_for(fw, fh) * (_rateScale ?: 1000) / 1000];
        p.encoder.outputHandler = ^(const uint8_t *data, size_t len, BOOL keyFrame,
                                    uint16_t dx, uint16_t dy, uint16_t dw, uint16_t dh) {
            freerdp_peer *peer = weak.peer;
            if (peer)
                rdp_peer_send_h264_frame(peer, epoch, idx, data, len, fw, fh,
                                         keyFrame ? true : false, dx, dy, dw, dh);
        };
        [p.encoder start];

        p.capture = [[ScreenCapture alloc] initWithDisplayID:p.display.displayID];
        __weak FrameEncoder *wenc = p.encoder;
        __weak ScreenCapture *wcap = p.capture;
        __weak RDPMonitorPipeline *wpipe = p;
        __block BOOL owesFullFrame = NO;   /* capture queue only */
        __block BOOL avc444Failed = NO;    /* capture queue only */
        p.capture.frameHandler = ^(IOSurfaceRef surface, uint32_t cw, uint32_t ch,
                                   CGRect dirty) {
            (void)cw; (void)ch;
            /* Flow control BEFORE encoding: a frame already encoded is never
             * dropped (it would break the H.264 reference chain). The client
             * paints only a frame's region rects, so a skipped frame's changes
             * are owed: the next frame sent covers the whole surface. */
            freerdp_peer *fp = weak.peer;
            if (fp && !rdp_peer_gfx_can_send(fp)) {
                owesFullFrame = YES;
                [wcap refeedLastFrameAfterMs:33];
                return;
            }
            if (owesFullFrame) {
                owesFullFrame = NO;
                dirty = CGRectMake(0, 0, fw, fh);
            }
            uint16_t dx = (uint16_t)MAX(0.0, dirty.origin.x);
            uint16_t dy = (uint16_t)MAX(0.0, dirty.origin.y);
            uint16_t dw = (uint16_t)MIN((double)fw, dirty.size.width);
            uint16_t dh = (uint16_t)MIN((double)fh, dirty.size.height);
            /* A client without H.264 gets the pixels themselves, encoded in
             * software by the peer (RemoteFX progressive). */
            if (fp && rdp_peer_gfx_wants_raw(fp)) {
                if (IOSurfaceGetWidth(surface) != fw || IOSurfaceGetHeight(surface) != fh ||
                    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess)
                    return;
                rdp_peer_send_raw_frame(fp, epoch, idx,
                                        (const uint8_t *)IOSurfaceGetBaseAddress(surface),
                                        (uint32_t)IOSurfaceGetBytesPerRow(surface),
                                        fw, fh, dx, dy, dw, dh);
                IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
                return;
            }
            /* AVC444 on request: full-resolution colour, as two H.264 streams.
             * Whether the client takes it is known only once its capabilities
             * have arrived, so the encoder is made here, on first use. */
            int v444 = fp ? rdp_peer_gfx_avc444_version(fp, idx) : 0;
            if (v444) {
                RDPMonitorPipeline *pipe = wpipe;
                AVC444Encoder *e444 = pipe.encoder444;
                if (!e444 && pipe && !avc444Failed) {
                    e444 = [[AVC444Encoder alloc] initWithWidth:fw height:fh
                                                         bitrate:wenc.bitrateKbps version:v444];
                    e444.outputHandler = ^(const uint8_t *main, size_t mainLen,
                                           const uint8_t *aux, size_t auxLen, BOOL keyFrame,
                                           uint16_t kx, uint16_t ky, uint16_t kw, uint16_t kh) {
                        freerdp_peer *peer = weak.peer;
                        if (peer)
                            rdp_peer_send_avc444_frame(peer, epoch, idx, main, mainLen, aux, auxLen,
                                                       fw, fh, keyFrame ? true : false,
                                                       kx, ky, kw, kh);
                    };
                    if ([e444 start]) {
                        pipe.encoder444 = e444;
                    } else {
                        rdp_error("AVC444 encoder could not start for monitor %u — "
                                  "this monitor stays black; unset RDP_GFX_CODEC", idx);
                        avc444Failed = YES;
                        e444 = nil;
                    }
                }
                [e444 encodeFrame:surface dirtyX:dx dirtyY:dy dirtyW:dw dirtyH:dh];
                return;
            }
            [wenc encodeFrame:surface dirtyX:dx dirtyY:dy dirtyW:dw dirtyH:dh];
        };
        if (![p.capture startWithWidth:fw height:fh])
            rdp_error("screen capture FAILED on display %u — monitor %u will be black "
                      "until Screen Recording is granted", p.display.displayID, i);
        [pipes addObject:p];
        rdp_info("monitor %u: %ux%u px at (%d,%d), %u kbps, display %u (%ux%u pt%s)%s",
                 i, fw, fh, m->x, m->y, bitrate_for(fw, fh), p.display.displayID,
                 p.display.pointsWide, p.display.pointsHigh,
                 p.display.hiDPI ? " HiDPI" : "", m->primary ? " primary" : "");
    }
    [self publishPipelines:pipes];
    [self startRateTimer];

    if (allVirtual) {
        CGRect rects[RDP_MAX_MONITORS];
        CGDirectDisplayID dids[RDP_MAX_MONITORS];
        for (uint32_t i = 0; i < layout.count; i++) {
            const RDPMonitor *m = &layout.monitors[i];
            rects[i] = CGRectMake(m->x, m->y, m->width, m->height);
            dids[i]  = displays[i].displayID;
        }
        [_injector setMonitorRects:rects displays:dids count:layout.count];
    } else {
        [_injector setSingleDisplay:displays[0].displayID
                        sourceWidth:layout.desktopWidth
                       sourceHeight:layout.desktopHeight];
    }
    if (_cursor) _cursor.pixelsPerPoint = [self primaryPixelsPerPoint];
    return YES;
}

- (void)disconnect {
    rdp_info("disconnecting %s", _address.UTF8String);
    /* The peer loop polls this state every <=50ms and exits when it sees
     * Disconnecting, after which teardown runs on the session queue. */
    _sessionState = RDPSessionStateDisconnecting;
}

- (void)disconnectForHandover {
    rdp_info("handing %s's session over to its new connection", _address.UTF8String);
    atomic_store(&_handover, true);          /* before the state: teardown reads it */
    /* If the old connection is in fact alive (the user sat down at another
     * machine), its client must not reconnect and take the session back. */
    atomic_store(&_closeReason, RDPCloseOtherConnection);
    _sessionState = RDPSessionStateDisconnecting;
}

- (void)disconnectSuperseded {
    rdp_info("disconnecting %s: another connection takes over", _address.UTF8String);
    atomic_store(&_closeReason, RDPCloseOtherConnection);
    _sessionState = RDPSessionStateDisconnecting;
}

- (void)adoptParkedDisplays:(RDPParkedDisplays *)parked {
    _adopted = parked;
}

- (BOOL)waitForTeardown:(NSTimeInterval)timeout {
    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW,
                                             (int64_t)(timeout * NSEC_PER_SEC));
    long rc = dispatch_semaphore_wait(_teardownSem, deadline);
    if (rc != 0)
        rdp_error("timed out after %.0fs waiting for %s to release its display",
                  timeout, _address.UTF8String);
    return rc == 0;
}

/* Adaptive bitrate: every 500 ms look at the GFX ack pressure and move the encoders'
 * average bitrate between 15% and 100% of bitrate_for(). */
- (void)startRateTimer {
    if (_rateTimer) return;
    if (!_rateScale) _rateScale = 1000;
    /* Not the session queue: the peer loop occupies it for the whole session. */
    _rateQueue = dispatch_queue_create("com.macosrdp.rate", DISPATCH_QUEUE_SERIAL);
    _rateTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _rateQueue);
    dispatch_source_set_timer(_rateTimer, dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC),
                              500 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
    __weak typeof(self) weak = self;
    dispatch_source_set_event_handler(_rateTimer, ^{
        typeof(self) s = weak;
        if (!s || !s->_peer) return;
        bool changed = false; uint32_t maxIf = 0, skips = 0; double lat = 0;
        uint32_t scale = rdp_peer_gfx_rate_step(s->_peer, &changed, &maxIf, &lat, &skips);
        if (skips > 0 || maxIf > 3)
            rdp_verbose("flow: peak in-flight %u, %u capture(s) skipped, ack latency %.0f ms",
                        maxIf, skips, lat);
        if (!changed) return;
        s->_rateScale = scale;
        for (RDPMonitorPipeline *p in [s pipelineSnapshot]) {
            uint32_t target = bitrate_for(p.encoder.width, p.encoder.height);
            uint32_t kbps = MAX(target * scale / 1000, 300u);
            uint32_t old = p.encoder.bitrateKbps;
            [p.encoder setBitrateKbps:kbps];
            [p.encoder444 setBitrateKbps:kbps];
            rdp_verbose("adaptive bitrate: %u -> %u kbps (target %u, scale %u/1000, "
                        "ack latency %.0f ms, peak in-flight %u)",
                        old, kbps, target, scale, lat, maxIf);
        }
    });
    dispatch_resume(_rateTimer);
}

- (void)teardown {
    if (_rateTimer) {
        dispatch_source_cancel(_rateTimer);
        dispatch_sync(_rateQueue, ^{});   /* a running tick finishes before the peer goes */
        _rateTimer = nil;
    }
    rdp_verbose("tearing down session for %s", _address.UTF8String);
    [_injector releaseAll];   /* never leave Cmd or a mouse button held */
    [_keyboardLayout restore];
    [_cursor stop];
    NSArray<RDPMonitorPipeline *> *pipes = [self pipelineSnapshot];
    for (RDPMonitorPipeline *p in pipes) [p.capture stop];
    for (RDPMonitorPipeline *p in pipes) { [p.encoder stop]; [p.encoder444 stop]; }
    [_audioSink invalidate];   /* before rdp_peer_destroy below */
    if (_audio) {
        AudioCapture *audio = _audio;
        /* On the start queue, so a start still waiting on macOS finishes first.
         * Not waited for: a stuck start can't hold up the teardown. */
        dispatch_async(_audioQueue, ^{ [audio stop]; });
        _audio = nil;
    }
    [_clipboard stop];

    /* Reconnection: when the connection was lost (or this user's new connection
     * is taking over), the client is expected back. Keep the virtual displays,
     * the arrangement and the keep-awake / dim state for it instead of putting
     * the Mac back and rebuilding everything seconds later — that is what moves
     * every window. Ended on purpose (the user closed the client, another user,
     * idle timeout, server stop): put the Mac back now. */
    NSString *user = self.authenticatedUser;
    BOOL reconnectable = _mediaStarted && user.length > 0 &&
        (_connectionLost || atomic_load(&_handover)) && rdp_reconnect_grace_seconds() > 0;
    BOOL allVirtual = pipes.count > 0 && _arrangement != nil;
    for (RDPMonitorPipeline *p in pipes)
        if (!p.display.isVirtual) allVirtual = NO;

    RDPParkedDisplays *parked = nil;
    if (reconnectable && allVirtual) {
        NSMutableArray<VirtualDisplay *> *kept = [NSMutableArray array];
        for (RDPMonitorPipeline *p in pipes) [kept addObject:p.display];
        parked = [[RDPParkedDisplays alloc] initWithUser:user displays:kept
                                             arrangement:_arrangement
                                          displayControl:_displayControl];
        rdp_info("reconnect: connection to %s %s — keeping %lu display(s) for it to resume",
                 _address.UTF8String, _connectionLost ? "lost" : "superseded",
                 (unsigned long)kept.count);
    } else {
        [_displayControl stop];
        NSMutableArray<NSNumber *> *virtualIDs = [NSMutableArray array];
        for (RDPMonitorPipeline *p in pipes) {
            if (p.display.isVirtual) [virtualIDs addObject:@(p.display.displayID)];
            [p.display destroy];
        }
        [_arrangement restoreAfterRemoving:virtualIDs];
    }
    [self publishPipelines:@[]];
    _displayControl = nil;
    _arrangement = nil;
    /* Displays handed to this session that it never got to use. */
    if (_adopted) { [_adopted destroy]; _adopted = nil; }

    if (_peer) {
        /* FreeRDP owns the socket once the peer is initialized (its transport's
         * socket BIO is BIO_CLOSE) and closes it here. Closing it again is not
         * harmless: by then the accept queue may have handed the same descriptor
         * number to the next connection — exactly what happens when a client
         * reconnects the moment its old connection drops — and the second close
         * would kill that new connection. */
        rdp_peer_destroy(_peer);
        _peer = NULL;
        _fd = -1;
    }
    if (_fd >= 0) { close(_fd); _fd = -1; }

    _sessionState = RDPSessionStateDisconnected;
    rdp_info("session torn down for %s", _address.UTF8String);

    /* Before the semaphore: a session waiting to take over must find what this
     * one parked. The server also settles this session's reconnect cookie. */
    id<RDPSessionDelegate> delegate = self.delegate;
    if ([delegate respondsToSelector:@selector(session:didEndReconnectable:parked:)])
        [delegate session:self didEndReconnectable:reconnectable parked:parked];
    else
        [parked destroy];

    /* Signal anyone waiting on takeover that our display is now released. Done
     * here (on the session queue, after destroy) rather than via the main-queue
     * delegate hop below — the main run loop does not run in this daemon, so the
     * semaphore is the reliable cross-thread completion signal. */
    dispatch_semaphore_signal(_teardownSem);

    [self endWithError:nil];
}

- (void)endWithError:(NSError *)error {
    /* Notify on a background queue, NOT the main queue: this daemon's main thread
     * blocks in kevent() with no running main run loop, so a main-queue async
     * would never fire and the server would never remove this session. */
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        [self.delegate sessionDidEnd:self error:error];
    });
}

@end
