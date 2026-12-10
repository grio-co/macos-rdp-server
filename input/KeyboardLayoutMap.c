#include "input/KeyboardLayoutMap.h"
#include <stddef.h>

#define L(name) "com.apple.keylayout." name

typedef struct { uint32_t klid; const char *mac; } KlidEntry;

/* Full KLIDs: the high word picks a variant of a language's layout. */
static const KlidEntry kExact[] = {
    { 0x00000409, L("US") },
    { 0x00010409, L("Dvorak") },
    { 0x00020409, L("USInternational-PC") },
    { 0x00030409, L("Dvorak-Left") },
    { 0x00040409, L("Dvorak-Right") },
    { 0x00000809, L("British-PC") },
    { 0x00001809, L("Irish") },
    { 0x00000407, L("German") },
    { 0x00000807, L("SwissGerman") },
    { 0x0000040C, L("French-PC") },
    { 0x0000080C, L("Belgian") },
    { 0x0000100C, L("SwissFrench") },
    { 0x00000C0C, L("CanadianFrench-PC") },
    { 0x00001009, L("CanadianFrench-PC") },
    { 0x00011009, L("Canadian-CSA") },
    { 0x00000813, L("Belgian") },
    { 0x00000413, L("Dutch") },
    { 0x00000410, L("Italian-Pro") },
    { 0x0000040A, L("Spanish-ISO") },
    { 0x00000C0A, L("Spanish-ISO") },
    { 0x0000080A, L("LatinAmerican") },
    { 0x00000816, L("Portuguese") },
    { 0x00000416, L("Brazilian-ABNT2") },
    { 0x00010416, L("Brazilian-ABNT2") },
    { 0x0000041D, L("Swedish-Pro") },
    { 0x00000414, L("Norwegian") },
    { 0x00000406, L("Danish") },
    { 0x0000040B, L("Finnish") },
    { 0x0000040F, L("Icelandic") },
    { 0x00000415, L("PolishPro") },
    { 0x00010415, L("Polish") },
    { 0x00000405, L("Czech") },
    { 0x00010405, L("Czech-QWERTY") },
    { 0x0000041B, L("Slovak") },
    { 0x0001041B, L("Slovak-QWERTY") },
    { 0x0000040E, L("Hungarian") },
    { 0x0000041A, L("Croatian-PC") },
    { 0x00000424, L("Slovenian") },
    { 0x00000418, L("Romanian") },
    { 0x00010418, L("Romanian-Standard") },
    { 0x00000402, L("Bulgarian") },
    { 0x00000419, L("RussianWin") },
    { 0x00000422, L("Ukrainian-PC") },
    { 0x00020422, L("Ukrainian-PC") },
    { 0x00000408, L("Greek") },
    { 0x0000041F, L("Turkish-QWERTY-PC") },
    { 0x0001041F, L("Turkish") },
    { 0x0000040D, L("Hebrew-PC") },
    { 0x00000401, L("ArabicPC") },
    { 0x00000425, L("Estonian") },
    { 0x00000426, L("Latvian") },
    { 0x00010427, L("Lithuanian") },
};

/* Primary language (low 10 bits of the language id) when the exact layout is
 * not listed: en-AU, de-AT, es-AR and the like use their language's main
 * layout. Only languages where that holds. */
static const KlidEntry kByLanguage[] = {
    { 0x09, L("US") },
    { 0x07, L("German") },
    { 0x0C, L("French-PC") },
    { 0x0A, L("Spanish-ISO") },
    { 0x10, L("Italian-Pro") },
    { 0x16, L("Portuguese") },
    { 0x13, L("Dutch") },
    { 0x1D, L("Swedish-Pro") },
    { 0x19, L("RussianWin") },
};

const char *rdp_kbd_mac_layout_for_klid(uint32_t klid) {
    if (klid == 0) return NULL;
    for (size_t i = 0; i < sizeof(kExact) / sizeof(kExact[0]); i++)
        if (kExact[i].klid == klid) return kExact[i].mac;
    /* An input method (high nibble E: Chinese, Japanese, Korean IMEs): the
     * characters come from the IME, not from a layout to mirror. */
    if ((klid & 0xF0000000u) == 0xE0000000u) return NULL;
    /* An unlisted variant of a listed language id: its standard layout. */
    uint32_t lang = klid & 0xFFFFu;
    if (lang != klid)
        for (size_t i = 0; i < sizeof(kExact) / sizeof(kExact[0]); i++)
            if (kExact[i].klid == lang) return kExact[i].mac;
    for (size_t i = 0; i < sizeof(kByLanguage) / sizeof(kByLanguage[0]); i++)
        if (kByLanguage[i].klid == (lang & 0x3FFu)) return kByLanguage[i].mac;
    return NULL;
}
