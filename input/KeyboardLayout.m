#import "input/KeyboardLayout.h"
#import <Carbon/Carbon.h>
#include "input/KeyboardLayoutMap.h"
#define RDP_LOG_COMPONENT "keyboard"
#include "logging/RDPLog.h"

static NSString *source_id(TISInputSourceRef src) {
    return src ? (__bridge NSString *)TISGetInputSourceProperty(src, kTISPropertyInputSourceID) : nil;
}

static BOOL should_follow_client(void) {
    const char *mode = getenv("RDP_KEYBOARD_LAYOUT");
    if (mode && strcmp(mode, "keep") == 0) return NO;
    if (mode && strcmp(mode, "client") == 0) return YES;
    const char *shared = getenv("RDP_SHARED_MODE");
    return !(shared && strcmp(shared, "1") == 0);
}

@implementation KeyboardLayoutSwitcher {
    /* Main thread only. */
    TISInputSourceRef _original;     /* what the user had selected; retained */
    TISInputSourceRef _selected;     /* what we selected; retained */
    BOOL              _enabledByUs;  /* _selected was not in the user's input menu */
}

- (void)applyClientLayout:(uint32_t)klid {
    if (!should_follow_client()) {
        rdp_verbose("client keyboard layout 0x%08x: the Mac's input source is left alone", klid);
        return;
    }
    const char *want = rdp_kbd_mac_layout_for_klid(klid);
    if (!want) {
        rdp_verbose("client keyboard layout 0x%08x has no Mac counterpart — input source unchanged",
                    klid);
        return;
    }
    NSString *wantID = [NSString stringWithUTF8String:want];
    dispatch_async(dispatch_get_main_queue(), ^{ [self selectOnMain:wantID klid:klid]; });
}

- (void)selectOnMain:(NSString *)wantID klid:(uint32_t)klid {
    if (_original) return;           /* already applied for this session */
    TISInputSourceRef layout = TISCopyCurrentKeyboardLayoutInputSource();
    BOOL same = [source_id(layout) isEqualToString:wantID];
    if (layout) CFRelease(layout);
    if (same) {
        rdp_verbose("client keyboard layout 0x%08x: the Mac already uses %s", klid,
                    wantID.UTF8String);
        return;
    }

    NSDictionary *filter = @{ (__bridge NSString *)kTISPropertyInputSourceID : wantID };
    CFArrayRef found = TISCreateInputSourceList((__bridge CFDictionaryRef)filter, true);
    if (!found || CFArrayGetCount(found) == 0) {
        if (found) CFRelease(found);
        rdp_info("client keyboard layout 0x%08x wants %s, which this Mac does not have — "
                 "input source unchanged", klid, wantID.UTF8String);
        return;
    }
    TISInputSourceRef target = (TISInputSourceRef)CFRetain(CFArrayGetValueAtIndex(found, 0));
    CFRelease(found);

    CFBooleanRef enabled = TISGetInputSourceProperty(target, kTISPropertyInputSourceIsEnabled);
    BOOL enabledByUs = NO;
    if (enabled != kCFBooleanTrue) {
        OSStatus es = TISEnableInputSource(target);
        if (es != noErr) {
            rdp_error("could not add %s to the input sources (%d)", wantID.UTF8String, (int)es);
            CFRelease(target);
            return;
        }
        enabledByUs = YES;
    }

    TISInputSourceRef original = TISCopyCurrentKeyboardInputSource();
    OSStatus ss = TISSelectInputSource(target);
    if (ss != noErr) {
        rdp_error("could not select %s (%d)", wantID.UTF8String, (int)ss);
        if (enabledByUs) TISDisableInputSource(target);
        if (original) CFRelease(original);
        CFRelease(target);
        return;
    }
    _original    = original;
    _selected    = target;
    _enabledByUs = enabledByUs;
    rdp_info("keyboard layout follows the client (0x%08x): %s selected, was %s%s", klid,
             wantID.UTF8String, source_id(original).UTF8String ?: "(unknown)",
             enabledByUs ? "; added to the input sources for this session" : "");
}

- (void)restore {
    if ([NSThread isMainThread]) { [self restoreOnMain]; return; }
    /* Waited for (briefly): at daemon shutdown the main run loop stops right
     * after the sessions are torn down, and a block still queued then would
     * never run, leaving the Mac on the client's layout. */
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_main_queue(), ^{
        [self restoreOnMain];
        dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) != 0)
        rdp_error("the main thread did not restore the input source in time");
}

- (void)restoreOnMain {
    if (!_original && !_selected) return;
    /* Only if ours is still the selected one: a user who picked another source
     * in the meantime keeps it. */
    TISInputSourceRef current = TISCopyCurrentKeyboardInputSource();
    BOOL stillOurs = [source_id(current) isEqualToString:source_id(_selected)];
    if (current) CFRelease(current);
    if (_original && stillOurs) {
        OSStatus s = TISSelectInputSource(_original);
        if (s == noErr) rdp_info("keyboard layout back to %s", source_id(_original).UTF8String);
        else            rdp_error("could not restore the input source %s (%d)",
                                  source_id(_original).UTF8String, (int)s);
    }
    if (_enabledByUs && _selected) TISDisableInputSource(_selected);
    if (_original) { CFRelease(_original); _original = NULL; }
    if (_selected) { CFRelease(_selected); _selected = NULL; }
    _enabledByUs = NO;
}

- (void)dealloc {
    /* -restore was not called and cannot run now; do not leak the refs. */
    if (_original) CFRelease(_original);
    if (_selected) CFRelease(_selected);
}

@end
