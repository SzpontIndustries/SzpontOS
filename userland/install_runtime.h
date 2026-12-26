#ifndef SZPONT_INSTALL_RUNTIME_H
#define SZPONT_INSTALL_RUNTIME_H
#include <stdint.h>

/* The order of these two lists is the SZDEP002 crc[] wire format. */
static const char *const boot_programs[] = {"bin/init", "bin/login", "bin/sh"};
static const char *const boot_libraries[] = {
    "lib/libc.so", "lib/libm.so", "lib/libszpontaccounts.so", "lib/libszpontinstall.so"
};
static const char *const desktop_programs[] = {
    "usr/bin/startx", "usr/bin/Xorg", "usr/bin/xkbcomp", "usr/bin/szpontlogin", "usr/bin/szpontdesktop"
};
#define GREETER_CONFIG "etc/szpontlogin.conf"
#define XKB_LINK "usr/share/X11/xkb"
#define XKB_TARGET "../xkeyboard-config-2"
/* Include the indirect dependencies of Xorg, xkbcomp and libszpontui. */
static const char *const desktop_libraries[] = {
    "usr/lib/libX11.so.6", "usr/lib/libXfont2.so.2", "usr/lib/libxcb.so.1",
    "usr/lib/libXau.so.6", "usr/lib/libXdmcp.so.6", "usr/lib/libszpontui.so.1",
    "usr/lib/libstdc++.so.6", "usr/lib/libpixman-1.so.0", "usr/lib/libpciaccess.so.0",
    "usr/lib/libxshmfence.so.1", "usr/lib/libdrm.so.2", "usr/lib/libxcvt.so.0",
    "usr/lib/libfontenc.so.1", "usr/lib/libz.so.1", "usr/lib/libxkbfile.so.1",
    "usr/lib/libharfbuzz.so.0", "usr/lib/libfreetype.so.6", "usr/lib/libXext.so.6"
};
static const char *const xkb_assets[] = {
    "usr/share/xkeyboard-config-2/rules/base", "usr/share/xkeyboard-config-2/symbols/pl",
    "usr/share/xkeyboard-config-2/symbols/us", "usr/share/xkeyboard-config-2/symbols/pc",
    "usr/share/xkeyboard-config-2/keycodes/evdev", "usr/share/xkeyboard-config-2/types/complete",
    "usr/share/xkeyboard-config-2/compat/complete"
};
#define RUNTIME_COUNT(list) (sizeof(list) / sizeof((list)[0]))
#define XORG_HARDWARE "etc/X11/xorg.conf"
#define XORG_SOFTWARE "etc/X11/xorg-sw.conf"
enum {
    RUNTIME_LINK_LIMIT = 16,
    RUNTIME_MANIFEST_MAX = RUNTIME_COUNT(boot_programs) + RUNTIME_COUNT(desktop_programs) +
        (RUNTIME_COUNT(boot_libraries) + RUNTIME_COUNT(desktop_libraries)) * (RUNTIME_LINK_LIMIT + 1) +
        RUNTIME_COUNT(xkb_assets) + 2, /* XKB link and greeter */
    RUNTIME_XORG_COUNT = 2
};

/* Desktop extension of the original source binding. CRCs follow the
 * catalog order, with library checksums taken at the final regular file. */
typedef struct {
    uint32_t programs[RUNTIME_COUNT(desktop_programs)], libraries[RUNTIME_COUNT(desktop_libraries)];
    uint32_t assets[RUNTIME_COUNT(xkb_assets)], greeter;
} desktop_crc_t;
#endif
