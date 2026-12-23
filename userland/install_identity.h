#ifndef SZPONT_INSTALL_IDENTITY_H
#define SZPONT_INSTALL_IDENTITY_H

#include "install_commit.h"

#define INSTALL_FSTAB_PATH "etc/fstab"
#define INSTALL_FSTAB_LIMIT 4096
#define INSTALL_FSTAB_FORMAT "PARTUUID=%s / ext2 rw 0 1\n"

static inline bool valid_fstab_metadata(const struct stat *st) {
    return S_ISREG(st->st_mode) && st->st_uid == 0 && st->st_gid == 0 && !(st->st_mode & 0022);
}

/* Parse complete records in place. Only the root mount belongs to the
 * installation identity; options and other mount sources may change. */
static inline bool valid_fstab_root(char *data, const char *uuid) {
    bool found = false;
    char *lines = NULL;
    for (char *line = strtok_r(data, "\n", &lines); line; line = strtok_r(NULL, "\n", &lines)) {
        char *fields = NULL, *field[6];
        unsigned count = 0;
        for (char *p = strtok_r(line, " \t\r", &fields); p && *p != '#'; p = strtok_r(NULL, " \t\r", &fields)) {
            if (count == 6 || (count >= 4 && p[strspn(p, "0123456789")])) return false;
            field[count++] = p;
        }
        if (!count) continue;
        if (count < 4) return false;
        if (strcmp(field[1], "/")) continue;
        if (found || strncmp(field[0], "PARTUUID=", 9) || strcmp(field[0] + 9, uuid) ||
            strcmp(field[2], "ext2")) return false;
        found = true;
    }
    return found;
}

static inline identity_status_t check_install_fstab(const char *path, const char *uuid) {
    char data[INSTALL_FSTAB_LIMIT + 1];
    if (!canonical_partuuid(uuid)) return IDENTITY_INVALID;
    size_t used;
    identity_status_t status = read_identity(path, data, sizeof(data), valid_fstab_metadata, &used);
    if (status != IDENTITY_VALID) return status;
    if (data[used - 1] != '\n' || memchr(data, 0, used)) return IDENTITY_INVALID;
    data[used] = 0;
    return valid_fstab_root(data, uuid) ? IDENTITY_VALID : IDENTITY_INVALID;
}

static inline bool valid_install_fstab(const char *path, const char *uuid) {
    return check_install_fstab(path, uuid) == IDENTITY_VALID;
}

#endif
