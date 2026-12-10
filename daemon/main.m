#import "display/VirtualDisplay.h"
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ApplicationServices/ApplicationServices.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <syslog.h>
#import <signal.h>
#import <unistd.h>
#import "daemon/RDPServer.h"
#import "daemon/RDPSession.h"
#import "daemon/AutoUpdate.h"
#import "daemon/SecurityPolicy.h"
#import "daemon/DisplayControl.h"
#import "input/KeyboardLayout.h"
#import "audio/AudioCapture.h"
#define RDP_LOG_COMPONENT "main"
#include "logging/RDPLog.h"

/* Report this binary's TCC permission state using the official preflight APIs
 * (no Full Disk Access or TCC.db poking needed — they answer for this exact
 * binary's identity). Prints a parseable summary; exits 0 only if BOTH are
 * granted, so scripts can gate on the exit code. */
static int check_permissions(void) {
    BOOL screen = CGPreflightScreenCaptureAccess();
    BOOL access = AXIsProcessTrusted();
    fprintf(stdout, "screen_recording=%s\n", screen ? "granted" : "denied");
    fprintf(stdout, "accessibility=%s\n",    access ? "granted" : "denied");
    /* Informational: audio is optional, so it doesn't change the exit code. */
    fprintf(stdout, "system_audio_recording=%s\n", [AudioCapture capturePermission].UTF8String);
    return (screen && access) ? 0 : 1;
}

@interface AppDelegate : NSObject <RDPServerDelegate>
@end

@implementation AppDelegate

- (void)serverDidAcceptSession:(RDPSession *)session {
    rdp_info("client connected from %s", session.clientAddress.UTF8String);
}

- (void)serverSession:(RDPSession *)session didEndWithError:(NSError *)error {
    if (error)
        rdp_error("session %s ended: %s",
                  session.clientAddress.UTF8String,
                  error.localizedDescription.UTF8String);
    else
        rdp_info("session %s ended cleanly", session.clientAddress.UTF8String);
}

@end

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  --port <n>            TCP port to listen on (default: 3389)\n"
        "  --log-level <l>       error|info|verbose|debug (default: info)\n"
        "  --bind <addr>         listen address: IPv4, IPv6, localhost (default: all, dual-stack;\n"
        "                        env RDP_BIND_ADDRESS)\n"
        "  --set-nla-password [user]  verify the Mac password and store its NLA (NTLM) hash, then exit\n"
        "  --clear-nla [user]    remove the stored NLA hash for the user, then exit\n"
        "  --check-permissions   report Screen Recording, Accessibility + System Audio Recording, then exit\n",
        prog);
}

int main(int argc, char *argv[]) {
    @autoreleasepool {
        openlog("macos-rdp-daemon", LOG_PID | LOG_NDELAY, LOG_DAEMON);

        /* Helper mode, spawned by VirtualDisplay: select one display's mode, exit. */
        if (argc >= 6 && strcmp(argv[1], "--set-display-mode") == 0)
            return [VirtualDisplay runSetModeHelperWithArgc:argc - 2 argv:argv + 2];

        /* Connect to the window server and register for display changes on the
         * MAIN thread, before any other thread touches CoreGraphics. CG delivers
         * display notifications — which are also what keeps this process's view
         * of display geometry current — on the run loop of the thread that
         * connected first. Session threads never run theirs, so without this no
         * notification ever arrived and CGDisplayBounds lagged virtual-display
         * changes until the next display-configuration call. */
        [VirtualDisplay prepareOnMainThread];

        /* A LaunchDaemon starts with no HOME. WinPR's WTSOpenServer (used to
         * create the virtual-channel manager) resolves paths under HOME, so a
         * missing HOME makes freerdp_peer_context_new fail outright. Root's
         * home is /var/root. Set TMPDIR too for any scratch-file paths. */
        if (!getenv("HOME"))   setenv("HOME", "/var/root", 1);
        if (!getenv("TMPDIR")) setenv("TMPDIR", "/var/tmp", 1);

        uint16_t port = 3389;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
                port = (uint16_t)atoi(argv[++i]);
            } else if (strcmp(argv[i], "--log-level") == 0 && i + 1 < argc) {
                int lvl = rdp_log_level_from_string(argv[++i]);
                if (lvl >= 0) rdp_log_set_level((RDPLogLevel)lvl);
                else { fprintf(stderr, "Unknown log level '%s'\n", argv[i]); return 1; }
            } else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
                [SecurityPolicy setBindAddress:[NSString stringWithUTF8String:argv[++i]]];
            } else if (strcmp(argv[i], "--set-nla-password") == 0 ||
                       strcmp(argv[i], "--clear-nla") == 0) {
                BOOL set = (strcmp(argv[i], "--set-nla-password") == 0);
                NSString *who = (i + 1 < argc && argv[i + 1][0] != '-')
                    ? [NSString stringWithUTF8String:argv[i + 1]] : nil;
                return set ? [SecurityPolicy runSetNlaPassword:who]
                           : [SecurityPolicy runClearNla:who];
            } else if (strcmp(argv[i], "--check-permissions") == 0) {
                return check_permissions();
            } else if (strcmp(argv[i], "--help") == 0) {
                print_usage(argv[0]); return 0;
            }
        }
        const char *env = getenv("RDP_LOG_LEVEL");
        if (env) { int l = rdp_log_level_from_string(env); if (l >= 0) rdp_log_set_level((RDPLogLevel)l); }

        rdp_info("macos-rdp-daemon %s (build %s) starting (log level: %s)",
                 MACOS_RDP_VERSION, MACOS_RDP_BUILD_VERSION,
                 (const char *[]){"error","info","verbose","debug"}[rdp_log_get_level()]);

        /* SIGTERM/SIGINT keep SIG_IGN as their default disposition and are caught by
         * dispatch signal sources instead (kqueue underneath: zero polling). The
         * sources fire on their OWN serial queue, never the main thread: the main
         * thread now runs the main run loop (below) and may be parked inside an
         * NSPasteboard data-provider callback waiting for the RDP client, so
         * shutdown must not depend on it. */
        signal(SIGPIPE, SIG_IGN);
        signal(SIGTERM, SIG_IGN);
        signal(SIGINT,  SIG_IGN);

        __block RDPServer *server = nil;
        __block IOPMAssertionID daemonWakeAssertion = kIOPMNullAssertionID;
        __block BOOL shuttingDown = NO;
        dispatch_queue_t signalQueue = dispatch_queue_create("com.macosrdp.signals", DISPATCH_QUEUE_SERIAL);
        void (^onSignal)(void) = ^{
            if (shuttingDown) return;
            shuttingDown = YES;
            rdp_info("shutting down");
            if (daemonWakeAssertion != kIOPMNullAssertionID)
                IOPMAssertionRelease(daemonWakeAssertion);
            [server stop];
            closelog();
            /* Let the main thread fall out of its run loop and return from main(); if
             * it is stuck (e.g. blocked in a paste) force the exit. */
            CFRunLoopStop(CFRunLoopGetMain());
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), signalQueue, ^{ exit(0); });
        };
        dispatch_source_t termSrc = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, signalQueue);
        dispatch_source_t intSrc  = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT,  0, signalQueue);
        dispatch_source_set_event_handler(termSrc, onSignal);
        dispatch_source_set_event_handler(intSrc,  onSignal);
        dispatch_resume(termSrc);
        dispatch_resume(intSrc);

        /* An earlier run that died mid-session may have left the built-in panel
         * dimmed to black; put its brightness back before serving anyone. */
        [DisplayControl restoreBrightnessLeftDimmed];
        /* Likewise the keyboard layout, if that run had selected the client's. */
        [KeyboardLayoutSwitcher restoreInputSourceLeftSelected];

        AppDelegate *delegate = [[AppDelegate alloc] init];
        server = [[RDPServer alloc] initWithPort:port];
        server.delegate = delegate;

        NSError *error = nil;
        if (![server startWithError:&error]) {
            rdp_error("failed to start server on port %u: %s",
                      port, error.localizedDescription.UTF8String);
            return 1;
        }
        rdp_info("listening on port %u", port);

        /* Keep the system from idle-sleeping while the daemon is loaded, so an
         * open-lid Mac stays reachable on the LAN / Tailscale even when the user
         * is away. Without this the Mac goes idle, drops off the network, and
         * remote connections fail with 0x904. Per-session display-sleep assertions
         * are still held in DisplayControl for the duration of each session.
         * RDP_ALLOW_IDLE_SLEEP=1 disables this for setups where battery life
         * matters more than always-on reachability. */
        const char *allowSleep = getenv("RDP_ALLOW_IDLE_SLEEP");
        if (!(allowSleep && strcmp(allowSleep, "1") == 0)) {
            IOReturn ar = IOPMAssertionCreateWithName(
                kIOPMAssertionTypePreventUserIdleSystemSleep,
                kIOPMAssertionLevelOn,
                CFSTR("macos-rdp: daemon loaded (keep reachable)"),
                &daemonWakeAssertion);
            if (ar == kIOReturnSuccess)
                rdp_info("holding system-sleep assertion for daemon lifetime "
                         "(set RDP_ALLOW_IDLE_SLEEP=1 to disable)");
            else
                rdp_error("daemon-lifetime sleep assertion failed (0x%x) — "
                          "Mac may sleep and become unreachable", ar);
        }

        /* Start the silent self-updater (no-op if RDP_UPDATE_ENABLED=0). It
         * runs entirely on its own background serial queue + dispatch timer —
         * it never touches the main thread (which is about to run the main run loop). */
        [AutoUpdate start];

        /* Run the MAIN run loop on the main thread. NSPasteboard data providers (the
         * clipboard's delayed rendering of Windows files/images/HTML) and the main
         * dispatch queue are only serviced here. A long-period no-op timer
         * guarantees the loop always has a source, so CFRunLoopRun() parks until
         * the signal handler calls CFRunLoopStop() instead of returning at once. */
        CFRunLoopTimerRef keepAlive = CFRunLoopTimerCreateWithHandler(
            kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 3600.0, 3600.0, 0, 0,
            ^(CFRunLoopTimerRef t) { (void)t; });
        CFRunLoopAddTimer(CFRunLoopGetMain(), keepAlive, kCFRunLoopCommonModes);
        CFRunLoopRun();
        CFRunLoopRemoveTimer(CFRunLoopGetMain(), keepAlive, kCFRunLoopCommonModes);
        CFRelease(keepAlive);
        (void)termSrc; (void)intSrc;

        return 0;
    }
}
