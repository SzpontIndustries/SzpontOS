#ifndef SZPONT_BOOT_OPTIONS_H
#define SZPONT_BOOT_OPTIONS_H

#include "../lib/libszpontinstall/install_commit.h"

#define BOOT_CMDLINE_LIMIT 4095

enum boot_mode { BOOT_LIVE, BOOT_RESCUE, BOOT_ROOT, BOOT_INVALID };

struct boot_options {
    char partuuid[37];
    bool readonly;
    bool require_commit;
    bool rescue;
    bool text;
};

static inline bool valid_boot_partuuid(const struct boot_options *options) {
    const char *id = options->partuuid;
    if (options->require_commit) return canonical_partuuid(id);

    /* Sysfs exports GPT GUIDs and primary MBR partitions, matched case-insensitively. */
    if (strlen(id) == 11)
        return strspn(id, "0123456789abcdefABCDEF") == 8 && strncmp(id, "00000000", 8) &&
               id[8] == '-' && id[9] == '0' && id[10] >= '1' && id[10] <= '4';
    char lower[37];
    strcpy(lower, id);
    for (char *p = lower; *p; ++p)
        if (*p >= 'A' && *p <= 'F') *p += 'a' - 'A';
    return canonical_partuuid(lower);
}

/* Tokenize a complete, writable command line in place. Defer option errors
 * until all tokens have been checked for an explicit rescue request. */
static inline enum boot_mode parse_boot_options(char *line, struct boot_options *options) {
    *options = (struct boot_options){0};
    if (strlen(line) > BOOT_CMDLINE_LIMIT) return BOOT_INVALID;
    bool root = false, type = false, rw = false, invalid = false;
    char *state = NULL;
    for (char *p = strtok_r(line, " \t\r\n", &state); p; p = strtok_r(NULL, " \t\r\n", &state)) {
        if (!strcmp(p, "rescue")) { options->rescue = true; continue; }
        if (!strncmp(p, "root=", 5)) {
            static const char prefix[] = "root=PARTUUID=";
            if (root || strncmp(p, prefix, sizeof(prefix) - 1)) {
                invalid = true;
                continue;
            }
            root = true;
            const char *id = p + sizeof(prefix) - 1;
            size_t len = strlen(id);
            if (len >= sizeof(options->partuuid)) invalid = true;
            else memcpy(options->partuuid, id, len + 1);
        } else if (!strncmp(p, "rootfstype=", 11)) {
            if (type || strcmp(p, "rootfstype=ext2")) invalid = true;
            type = true;
        } else if (!strcmp(p, "ro")) options->readonly = true;
        else if (!strcmp(p, "rw")) rw = true;
        else if (!strcmp(p, INSTALL_COMMIT_OPTION)) options->require_commit = true;
        else if (!strcmp(p, INSTALL_TEXT_OPTION)) options->text = true;
    }
    /* Never infer a target from a legacy or ambiguous rescue entry. */
    if (options->rescue && (invalid || (rw && options->readonly) || !root ||
                            !options->require_commit || !valid_boot_partuuid(options))) {
        *options = (struct boot_options){.rescue = true};
        return BOOT_RESCUE;
    }
    if (invalid || (rw && options->readonly)) return BOOT_INVALID;
    if (!root) return options->require_commit || options->text ? BOOT_INVALID : BOOT_LIVE;
    return valid_boot_partuuid(options) ? BOOT_ROOT : BOOT_INVALID;
}

#endif
