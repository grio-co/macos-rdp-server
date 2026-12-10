#pragma once
#include <stdint.h>

/* Which Mac keyboard layout types what a Windows keyboard layout types.
 *
 * An RDP client sends key positions (scan codes), and names its keyboard layout
 * once, in the Client Core Data (keyboardLayout, a Windows KLID such as
 * 0x00000407 for German). A Windows host loads that layout for the session, so
 * the positions mean the same characters on both ends. The Mac equivalent is to
 * select the matching input source while the session lasts.
 *
 * Returns the input source id (e.g. "com.apple.keylayout.German"), or NULL when
 * there is nothing sensible to select: 0, an input method (Chinese, Japanese,
 * Korean), or a layout with no Mac counterpart. PC-style variants are preferred
 * where macOS ships one. Pure; tested in tests/test_keyboard_layout.c. */
const char *rdp_kbd_mac_layout_for_klid(uint32_t klid);
