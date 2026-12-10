#pragma once
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/*
 * KeyboardLayoutSwitcher: for the length of a session, selects the Mac keyboard
 * layout that matches the client's (see input/KeyboardLayoutMap.h), then puts
 * the user's own input source back.
 *
 * RDP_KEYBOARD_LAYOUT:
 *   unset    follow the client, except in shared mode (RDP_SHARED_MODE=1), where
 *            someone is typing at the Mac too
 *   client   follow the client always
 *   keep     never touch the Mac's input source
 *
 * A layout that is installed but not in the user's input menu is added for the
 * session and removed again afterwards. All input-source calls run on the main
 * thread. Both methods may be called from any thread; -restore waits (up to
 * 2 s) for the main thread to have done it.
 */
@interface KeyboardLayoutSwitcher : NSObject
/* klid: the client's Windows keyboard layout id (0 = unknown: nothing happens). */
- (void)applyClientLayout:(uint32_t)klid;
/* Back to what was selected before -applyClientLayout:. Safe to call always. */
- (void)restore;

/* Call once at daemon start, on the main thread. While the client's layout is
 * selected, what the user had is recorded in ~/.macos-rdp/input-source.plist;
 * if an earlier run died before putting it back, this does (and removes a
 * layout that run had added to the input menu). */
+ (void)restoreInputSourceLeftSelected;
@end

NS_ASSUME_NONNULL_END
