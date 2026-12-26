#ifndef SZPONT_INSTALL_COMMIT_H
#define SZPONT_INSTALL_COMMIT_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <SzpontInstall/install_identity_status.h>

#ifdef __cplusplus
extern "C" {
#endif

#define INSTALL_COMMIT_PATH "etc/szpontinstall.commit"
#define INSTALL_COMMIT_OPTION "szpontinstall.require_commit"
#define INSTALL_TEXT_OPTION "szpontinstall.text"
#define INSTALL_COMMIT_PREFIX "SZPONTINSTALL 1\nPARTUUID="
#define INSTALL_COMMIT_SIZE (sizeof(INSTALL_COMMIT_PREFIX) - 1 + 36 + 1)
#define INSTALL_HOME_PREFIX "HOME_PARTUUID="
#define INSTALL_HOME_COMMIT_SIZE (INSTALL_COMMIT_SIZE + sizeof(INSTALL_HOME_PREFIX) - 1 + 36 + 1)
#define INSTALL_V2_PREFIX "SZPONTINSTALL 2\nPARTUUID="
#define VOLUME_PREFIX "EXT2="
#define VOLUME_SIZE (sizeof(VOLUME_PREFIX) - 1 + 64 + 1)
typedef struct { uint8_t root[16], home[16]; } install_volumes_t;

static inline void encode_volumes(char *out, const install_volumes_t *v) {
    static const char hex[] = "0123456789abcdef";
    memcpy(out, VOLUME_PREFIX, sizeof(VOLUME_PREFIX) - 1);
    out += sizeof(VOLUME_PREFIX) - 1;
    for (unsigned i = 0; i < 32; i++) {
        unsigned byte = i < 16 ? v->root[i] : v->home[i - 16];
        *out++ = hex[byte >> 4];
        *out++ = hex[byte & 15];
    }
    *out++ = '\n';
    *out = 0;
}
#define INSTALL_COMMIT_UID 0
#define INSTALL_COMMIT_GID 0
#define INSTALL_COMMIT_MODE 0644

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

static inline bool valid_commit_metadata(const struct stat *st) {
    return S_ISREG(st->st_mode) && st->st_uid == INSTALL_COMMIT_UID && st->st_gid == INSTALL_COMMIT_GID &&
           (st->st_mode & 07777) == INSTALL_COMMIT_MODE &&
           (st->st_size == INSTALL_COMMIT_SIZE || st->st_size == INSTALL_HOME_COMMIT_SIZE ||
            st->st_size == INSTALL_COMMIT_SIZE + VOLUME_SIZE || st->st_size == INSTALL_HOME_COMMIT_SIZE + VOLUME_SIZE);
}

/* Only an initial ENOENT establishes absence. A disappearing file, short
 * read or failure to check the opened object leaves its identity unknown. */
static inline identity_status_t read_identity(const char *path, char *data, size_t capacity,
                                             bool (*valid_metadata)(const struct stat *), size_t *length) {
    struct stat st;
    if (lstat(path, &st)) return errno == ENOENT ? IDENTITY_MISSING : IDENTITY_IO;
    if (!valid_metadata(&st)) return IDENTITY_INVALID;
    int fd;
    do fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK); while (fd < 0 && errno == EINTR);
    if (fd < 0) return IDENTITY_IO;
    if (fstat(fd, &st)) {
        close(fd);
        return IDENTITY_IO;
    }
    if (!valid_metadata(&st) || st.st_size <= 0 || (size_t)st.st_size >= capacity)
        return close(fd) ? IDENTITY_IO : IDENTITY_INVALID;
    size_t used = 0;
    while (used < capacity) {
        ssize_t n = read(fd, data + used, capacity - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { close(fd); return IDENTITY_IO; }
        if (!n) break;
        used += n;
    }
    if (close(fd) || used != (size_t)st.st_size) return IDENTITY_IO;
    *length = used;
    return IDENTITY_VALID;
}

static inline identity_status_t read_volume_commit(const char *path, const char *uuid, char home[37],
                                                   install_volumes_t *volumes) {
    char expected[INSTALL_COMMIT_SIZE + 1], data[INSTALL_HOME_COMMIT_SIZE + VOLUME_SIZE + 1];
    memset(volumes, 0, sizeof(*volumes));
    home[0] = 0;
    if (!canonical_partuuid(uuid) ||
        snprintf(expected, sizeof(expected), INSTALL_COMMIT_PREFIX "%s\n", uuid) != INSTALL_COMMIT_SIZE)
        return IDENTITY_INVALID;
    size_t used;
    identity_status_t status = read_identity(path, data, sizeof(data), valid_commit_metadata, &used);
    if (status != IDENTITY_VALID) return status;
    if (used > INSTALL_HOME_COMMIT_SIZE) {
        used -= VOLUME_SIZE;
        memcpy(expected, INSTALL_V2_PREFIX, sizeof(INSTALL_V2_PREFIX) - 1);
        if (memcmp(data + used, VOLUME_PREFIX, sizeof(VOLUME_PREFIX) - 1) || data[used + VOLUME_SIZE - 1] != '\n')
            return IDENTITY_INVALID;
        static const char hex[] = "0123456789abcdef";
        const char *p = data + used + sizeof(VOLUME_PREFIX) - 1;
        for (unsigned i = 0; i < 32; i++, p += 2) {
            const char *hi = strchr(hex, p[0]), *lo = strchr(hex, p[1]);
            if (!*p || !p[1] || !hi || !lo) return IDENTITY_INVALID;
            (i < 16 ? volumes->root : volumes->home)[i % 16] = (hi - hex) * 16 + (lo - hex);
        }
        const uint8_t zero[16] = {0};
        if (!memcmp(volumes->root, zero, 16) || !memcmp(volumes->root, volumes->home, 16) ||
            (used == INSTALL_COMMIT_SIZE) != (!memcmp(volumes->home, zero, 16))) return IDENTITY_INVALID;
    }
    if (memcmp(data, expected, INSTALL_COMMIT_SIZE)) return IDENTITY_INVALID;
    if (used == INSTALL_COMMIT_SIZE) return IDENTITY_VALID;
    if (used != INSTALL_HOME_COMMIT_SIZE || data[used - 1] != '\n' ||
        memcmp(data + INSTALL_COMMIT_SIZE, INSTALL_HOME_PREFIX, sizeof(INSTALL_HOME_PREFIX) - 1))
        return IDENTITY_INVALID;
    memcpy(home, data + used - 37, 36);
    home[36] = 0;
    return canonical_partuuid(home) && strcmp(home, uuid) ? IDENTITY_VALID : IDENTITY_INVALID;
}

static inline identity_status_t read_install_commit(const char *path, const char *uuid, char home[37]) {
    install_volumes_t volumes;
    return read_volume_commit(path, uuid, home, &volumes);
}

static inline identity_status_t check_install_commit(const char *path, const char *uuid) {
    char home[37];
    return read_install_commit(path, uuid, home);
}

static inline bool valid_install_commit(const char *path, const char *uuid) {
    return check_install_commit(path, uuid) == IDENTITY_VALID;
}

#ifdef __cplusplus
}
#endif
#endif
