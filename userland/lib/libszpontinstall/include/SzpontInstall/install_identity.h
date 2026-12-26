#ifndef SZPONT_INSTALL_IDENTITY_H
#define SZPONT_INSTALL_IDENTITY_H

#include <SzpontInstall/install_commit.h>

#ifdef __cplusplus
extern "C" {
#endif

#define INSTALL_FSTAB_PATH "etc/fstab"
#define INSTALL_FSTAB_LIMIT 4096
#define INSTALL_HOME_FORMAT "PARTUUID=%s /home ext2 rw 0 2\n"
#define INSTALL_FSTAB_FORMAT "PARTUUID=%s / ext2 rw 0 1\n"

static inline bool valid_boot_permissions(uid_t uid, gid_t gid, mode_t mode) {
    return uid == 0 && gid == 0 && !(mode & 0022);
}

static inline bool valid_boot_directory_metadata(const struct stat *st) {
    return S_ISDIR(st->st_mode) && valid_boot_permissions(st->st_uid, st->st_gid, st->st_mode);
}

static inline bool valid_init_metadata(uid_t uid, gid_t gid, mode_t mode, off_t size) {
    return valid_boot_permissions(uid, gid, mode) && size > 0 && (mode & 0111);
}

static inline bool valid_fstab_metadata(const struct stat *st) {
    return S_ISREG(st->st_mode) && valid_boot_permissions(st->st_uid, st->st_gid, st->st_mode);
}

/* A non-NULL home output requests the complete managed mount identity. */
static inline bool parse_install_mounts(char *data, const char *uuid, char home[37]) {
    if (home) home[0] = 0;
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
        if (home && !strcmp(field[1], "/home")) {
            if (*home || strncmp(field[0], "PARTUUID=", 9) || !canonical_partuuid(field[0] + 9) ||
                !strcmp(field[0] + 9, uuid) || strcmp(field[2], "ext2") || strcmp(field[3], "rw")) return false;
            strcpy(home, field[0] + 9);
            continue;
        }
        if (strcmp(field[1], "/")) continue;
        if (found || strncmp(field[0], "PARTUUID=", 9) || strcmp(field[0] + 9, uuid) ||
            strcmp(field[2], "ext2")) return false;
        found = true;
    }
    return found;
}

static inline identity_status_t read_install_fstab(const char *path, const char *uuid, char home[37]) {
    char data[INSTALL_FSTAB_LIMIT + 1];
    if (!canonical_partuuid(uuid)) return IDENTITY_INVALID;
    size_t used;
    identity_status_t status = read_identity(path, data, sizeof(data), valid_fstab_metadata, &used);
    if (status != IDENTITY_VALID) return status;
    if (data[used - 1] != '\n' || memchr(data, 0, used)) return IDENTITY_INVALID;
    data[used] = 0;
    return parse_install_mounts(data, uuid, home) ? IDENTITY_VALID : IDENTITY_INVALID;
}

static inline identity_status_t check_install_fstab(const char *path, const char *uuid) {
    return read_install_fstab(path, uuid, NULL);
}

static inline bool valid_install_fstab(const char *path, const char *uuid) {
    return check_install_fstab(path, uuid) == IDENTITY_VALID;
}

typedef struct {
    identity_status_t etc, commit, fstab;
    char home[37];
    install_volumes_t volumes;
} install_identity_t;

typedef enum { IDENTITY_BOOT, IDENTITY_INSPECT } identity_mode_t;

#define check_install_identity(root, uuid, mode) \
    check_identity_paths(root "/etc", root "/" INSTALL_COMMIT_PATH, root "/" INSTALL_FSTAB_PATH, uuid, mode)

static inline install_identity_t check_identity_paths(const char *etc, const char *commit, const char *fstab,
                                                       const char *uuid, identity_mode_t mode) {
    install_identity_t result = {.commit = IDENTITY_UNCHECKED, .fstab = IDENTITY_UNCHECKED};
    struct stat st;
    if (lstat(etc, &st)) result.etc = errno == ENOENT ? IDENTITY_MISSING : IDENTITY_IO;
    else result.etc = valid_boot_directory_metadata(&st) ? IDENTITY_VALID : IDENTITY_INVALID;
    if (result.etc != IDENTITY_VALID) return result;

    char required[37];
    result.commit = read_volume_commit(commit, uuid, required, &result.volumes);
    /* Inspection needs fstab even for an absent or malformed marker. */
    if (result.commit == IDENTITY_VALID || (mode == IDENTITY_INSPECT && result.commit != IDENTITY_IO))
        result.fstab = read_install_fstab(fstab, uuid, result.home);
    if (result.commit == IDENTITY_VALID && result.fstab == IDENTITY_VALID && strcmp(required, result.home))
        result.fstab = IDENTITY_INVALID;
    return result;
}

#ifdef __cplusplus
}
#endif
#endif
