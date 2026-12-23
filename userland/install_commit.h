#ifndef SZPONT_INSTALL_COMMIT_H
#define SZPONT_INSTALL_COMMIT_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define INSTALL_COMMIT_PATH "etc/szpontinstall.commit"
#define INSTALL_COMMIT_OPTION "szpontinstall.require_commit"
#define INSTALL_COMMIT_PREFIX "SZPONTINSTALL 1\nPARTUUID="
#define INSTALL_COMMIT_SIZE (sizeof(INSTALL_COMMIT_PREFIX) - 1 + 36 + 1)

static inline bool canonical_partuuid(const char *uuid) {
    bool nonzero = false;
    for (unsigned i = 0; i < 36; i++) {
        char c = uuid[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else {
            if (!c || !strchr("0123456789abcdef", c)) return false;
            if (c != '0') nonzero = true;
        }
    }
    return nonzero && !uuid[36];
}

static inline bool valid_install_commit(const char *path, const char *uuid) {
    char expected[INSTALL_COMMIT_SIZE + 1], data[sizeof(expected)];
    struct stat st;
    if (!canonical_partuuid(uuid) ||
        snprintf(expected, sizeof(expected), INSTALL_COMMIT_PREFIX "%s\n", uuid) != INSTALL_COMMIT_SIZE ||
        lstat(path, &st) || !S_ISREG(st.st_mode) || st.st_size != INSTALL_COMMIT_SIZE) return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    size_t used = 0;
    while (used < sizeof(data)) {
        ssize_t n = read(fd, data + used, sizeof(data) - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { close(fd); return false; }
        if (!n) break;
        used += n;
    }
    return !close(fd) && used == INSTALL_COMMIT_SIZE && !memcmp(data, expected, used);
}

#endif
