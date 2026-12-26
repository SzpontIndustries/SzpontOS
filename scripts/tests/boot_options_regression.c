#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include "userland/init/boot_options.h"

#define GUID "01234567-89ab-cdef-0123-456789abcdef"
#define UPPER "01234567-89AB-CDEF-0123-456789ABCDEF"
#define ROOT "root=PARTUUID=" GUID
#define COMMIT "szpontinstall.require_commit"

static const struct {
    const char *line;
    enum boot_mode mode;
    const char *id;
    bool readonly, commit;
} cases[] = {
    /* Limine entries from install_engine.c and make_system_disk.py. */
    {ROOT " rootfstype=ext2 rw " COMMIT, BOOT_ROOT, GUID, false, true},
    {"rescue", BOOT_RESCUE, NULL, false, false},
    {"rescue " ROOT " rootfstype=ext2 rw " COMMIT, BOOT_ROOT, GUID, false, true},
    {ROOT " " COMMIT " rescue", BOOT_ROOT, GUID, false, true},
    {ROOT " rescue", BOOT_RESCUE, NULL, false, false},
    {ROOT " rootfstype=ext2 rw", BOOT_ROOT, GUID, false, false},
    {"", BOOT_LIVE, NULL, false, false},
    {"quiet console=ttyS0 rootdelay=1", BOOT_LIVE, NULL, false, false},
    {ROOT, BOOT_ROOT, GUID, false, false},
    {"ro\t" ROOT "\r\nquiet rescue=1 rwfoo " COMMIT "x", BOOT_ROOT, GUID, true, false},
    {COMMIT " " ROOT, BOOT_ROOT, GUID, false, true},
    {"root=PARTUUID=" UPPER, BOOT_ROOT, UPPER, false, false},
    {"root=PARTUUID=ABcd1234-04 ro", BOOT_ROOT, "ABcd1234-04", true, false},
    {"rescue root=bad ro rw", BOOT_RESCUE, NULL, false, false},
    {"root=bad ro rw " COMMIT " rescue", BOOT_RESCUE, NULL, false, false},
    {ROOT " rescue " ROOT, BOOT_RESCUE, NULL, false, false},
#define INVALID(line) {line, BOOT_INVALID, NULL, false, false}
    INVALID("root="),
    INVALID("root=/dev/sda2"),
    INVALID("root=PARTUUID="),
    INVALID("root=PARTUUID=01234567-89ab-cdef-0123-456789abcdeg"),
    INVALID("root=PARTUUID=01234567-89ab-cdef-0123-456789abcde"),
    INVALID(ROOT "0"),
    INVALID("root=PARTUUID=00000000-0000-0000-0000-000000000000 " COMMIT),
    INVALID("root=PARTUUID=" UPPER " " COMMIT),
    INVALID(COMMIT " root=PARTUUID=abcd1234-01"),
    INVALID("root=PARTUUID=00000000-01"),
    INVALID("root=PARTUUID=abcd1234-05"),
    INVALID(ROOT " rootfstype="),
    INVALID(ROOT " rootfstype=ext4"),
    INVALID(ROOT " rootfstype=ext2x"),
    INVALID(ROOT " " ROOT),
    INVALID("root=bad " ROOT),
    INVALID(ROOT " rootfstype=ext2 rootfstype=ext2"),
    INVALID("rootfstype=ext4 " ROOT " rootfstype=ext2"),
    INVALID("ro " ROOT " rw"),
    INVALID(ROOT " rw ro"),
    INVALID(COMMIT),
};

int main(void) {
    char line[4097];
    struct boot_options options;
    strcpy(line, ROOT " rw " COMMIT " szpontinstall.text");
    assert(parse_boot_options(line, &options) == BOOT_ROOT && options.text && options.require_commit &&
           !options.rescue && !strcmp(options.partuuid, GUID));
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        strcpy(line, cases[i].line);
        enum boot_mode mode = parse_boot_options(line, &options);
        if (mode == BOOT_RESCUE) assert(options.rescue && !options.partuuid[0]);
        if (mode == BOOT_ROOT) {
            const char *request = strstr(cases[i].line, "rescue");
            assert(options.rescue == (request && request[6] != '='));
        }
        if (mode != cases[i].mode || (mode == BOOT_ROOT &&
            (strcmp(options.partuuid, cases[i].id) || options.readonly != cases[i].readonly ||
             options.require_commit != cases[i].commit))) {
            fprintf(stderr, "Unexpected boot options for '%s' (mode %d)\n", cases[i].line, mode);
            return 1;
        }
    }

    /* The first 4095 bytes alone would select a valid root. */
    for (size_t length = 4094; length <= 4095; ++length) {
        memset(line, 'x', length);
        strcpy(line + length - strlen(" " ROOT), " " ROOT);
        assert(parse_boot_options(line, &options) == BOOT_ROOT);
        assert(!strcmp(options.partuuid, GUID));
    }
    memset(line, 'x', 4096);
    strcpy(line + 4095 - strlen(" " ROOT), " " ROOT "x");
    assert(parse_boot_options(line, &options) == BOOT_INVALID);
    memset(line, ' ', 4096);
    strcpy(line + 4096 - strlen(ROOT), ROOT);
    assert(parse_boot_options(line, &options) == BOOT_INVALID);
    puts("PASS init boot options");
    return 0;
}
