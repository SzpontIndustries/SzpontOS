#ifndef SZPONT_INSTALL_IDENTITY_H
#define SZPONT_INSTALL_IDENTITY_H

#include "install_commit.h"

#define INSTALL_FSTAB_PATH "etc/fstab"
#define INSTALL_FSTAB_LIMIT 4096
#define INSTALL_FSTAB_FORMAT "PARTUUID=%s / ext2 rw 0 1\n"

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

static inline bool valid_install_fstab(const char *path, const char *uuid) {
    char data[INSTALL_FSTAB_LIMIT + 1];
    struct stat st;
    if (!canonical_partuuid(uuid) || lstat(path, &st) || !S_ISREG(st.st_mode)) return false;
    int fd;
    do fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK); while (fd < 0 && errno == EINTR);
    if (fd < 0) return false;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > INSTALL_FSTAB_LIMIT) {
        close(fd);
        return false;
    }
    /* Require EOF at the advertised size, even after a valid root line. */
    size_t used = 0;
    while (used < sizeof(data)) {
        ssize_t n = read(fd, data + used, sizeof(data) - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { close(fd); return false; }
        if (!n) break;
        used += n;
    }
    if (close(fd) || used != (size_t)st.st_size || data[used - 1] != '\n' || memchr(data, 0, used)) return false;
    data[used] = 0;
    return valid_fstab_root(data, uuid);
}

#endif
