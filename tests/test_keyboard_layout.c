/* input/KeyboardLayoutMap.c: Windows keyboard layout id -> Mac input source. */
#include "input/KeyboardLayoutMap.h"
#include <stdio.h>
#include <string.h>

static int g_fail = 0;
static void expect(uint32_t klid, const char *want) {
    const char *got = rdp_kbd_mac_layout_for_klid(klid);
    char full[96] = "";
    if (want) snprintf(full, sizeof(full), "com.apple.keylayout.%s", want);
    if ((want == NULL) != (got == NULL) || (want && strcmp(got, full) != 0)) {
        g_fail++;
        printf("FAIL klid 0x%08x: want %s, got %s\n", klid, want ? full : "(none)",
               got ? got : "(none)");
    }
}

int main(void) {
    expect(0x00000409, "US");
    expect(0x00000809, "British-PC");
    expect(0x00000407, "German");
    expect(0x0000040C, "French-PC");
    expect(0x00000807, "SwissGerman");
    expect(0x0000100C, "SwissFrench");
    /* Variants are told apart by the high word. */
    expect(0x00010409, "Dvorak");
    expect(0x00020409, "USInternational-PC");
    expect(0x00010415, "Polish");
    expect(0x00000415, "PolishPro");
    /* An unlisted variant falls back to the language id's standard layout. */
    expect(0x00050409, "US");
    expect(0x00010407, "German");
    /* A regional language id with no layout of its own: the language's main one. */
    expect(0x00000C09, "US");           /* en-AU */
    expect(0x00000C07, "German");       /* de-AT */
    expect(0x00002C0A, "Spanish-ISO");  /* es-AR */
    /* Nothing to select. */
    expect(0, NULL);
    expect(0xE0010411, NULL);           /* Japanese IME */
    expect(0xE0010804, NULL);           /* Chinese IME */
    expect(0x00000411, NULL);           /* Japanese: no fallback layout */
    expect(0x0000041E, NULL);           /* Thai: not listed */
    if (g_fail) { printf("test_keyboard_layout: %d FAILED\n", g_fail); return 1; }
    printf("test_keyboard_layout: all passed\n");
    return 0;
}
