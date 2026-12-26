#ifndef SZPONT_INSTALL_RECORD_H
#define SZPONT_INSTALL_RECORD_H
#include <SzpontInstall/install_deploy.h>
#include <SzpontInstall/install_identity.h>
#include <assert.h>
#include <crypt.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

static_assert(sizeof(install_binding_t) == 169 && sizeof(install_source_t) == 272 &&
               sizeof(install_desktop_source_t) == 428 && sizeof(install_runtime_source_t) == 724,
               "installation records require a new version for layout changes");

static const char layout_pattern[] = "Option \"XkbLayout\" \"us\"";

static inline bool apply_xorg_layout(char *data, const char *keyboard) {
    char *layout = strstr(data, layout_pattern);
    if (!layout || strstr(data, "XkbLayout") != layout + sizeof("Option \"") - 1 ||
        strstr(layout + sizeof(layout_pattern) - 1, "XkbLayout") || !strstr(data, "Section \"Screen\"")) return false;
    memcpy(layout + sizeof(layout_pattern) - sizeof("us\""), keyboard, 2);
    return true;
}

static inline bool binding_metadata(const struct stat *st) {
    return valid_fstab_metadata(st) && st->st_nlink == 1 && (st->st_mode & 07777) == 0444;
}

static inline bool record_checksum(const void *data, size_t length, const uint8_t checksum[32]) {
    uint8_t digest[32];
    return !blake2b256(digest, data, length) && !memcmp(digest, checksum, sizeof(digest));
}

typedef struct {
    uint8_t version[8]; install_desktop_source_t runtime; uint8_t root[16], home[16];
    runtime_settings_t generated; uint8_t checksum[32];
} install_runtime_source_v004_t;
static_assert(sizeof(install_runtime_source_v004_t) == 692, "SZDEP004 wire layout changed");

/* Normalize only after exact framing. Older records occupy the nested
 * runtime prefix and retain their original checksum boundaries. */
static inline bool read_runtime_record(const char *path, const install_volumes_t *volumes,
                                       install_runtime_source_t *record, size_t *length, uint8_t digest[32]) {
    char data[sizeof(*record) + 1];
    size_t n;
    if (read_identity(path, data, sizeof(data), binding_metadata, &n) != IDENTITY_VALID) return false;
    memset(record, 0, sizeof(*record));
    install_desktop_source_t *desktop = &record->runtime;
    install_source_t *source = &desktop->source;
    install_binding_t *boot = &source->boot;
    if (n == sizeof(*record)) {
        memcpy(record, data, n);
        if (memcmp(record->version, "SZDEP005", 8) || memcmp(record->root, volumes->root, 16) ||
            memcmp(record->home, volumes->home, 16) ||
            !record_checksum(record, offsetof(install_runtime_source_t, checksum), record->checksum)) return false;
    } else if (n == 692) {
        install_runtime_source_v004_t old;
        memcpy(&old, data, sizeof(old));
        if (memcmp(old.version, "SZDEP004", 8) || memcmp(old.root, volumes->root, 16) ||
            memcmp(old.home, volumes->home, 16) ||
            !record_checksum(&old, offsetof(install_runtime_source_v004_t, checksum), old.checksum)) return false;
        memcpy(&record->runtime, &old.runtime, sizeof(old.runtime));
        memcpy(record->root, old.root, sizeof(old.root));
        memcpy(record->home, old.home, sizeof(old.home));
        record->generated = old.generated;
        memcpy(record->version, old.version, sizeof(old.version));
        memcpy(record->checksum, old.checksum, sizeof(old.checksum));
        if (record_checksum(&record->runtime, offsetof(install_desktop_source_t, checksum),
                            record->runtime.checksum) == false) return false;
    } else {
        if (n != sizeof(*desktop) && n != sizeof(*source) && n != sizeof(*boot) &&
            n != 428) return false;
        memcpy(desktop, data, n);
    }
    if (memcmp(boot->version, "SZBIND01", 8) || boot->profile > PROFILE_DESKTOP ||
        !record_checksum(boot, offsetof(install_binding_t, checksum), boot->checksum)) return false;
    if (n >= sizeof(*source) && (memcmp(source->version, n == sizeof(*source) ? "SZDEP002" : "SZDEP003", 8) ||
        !record_checksum(source, offsetof(install_source_t, checksum), source->checksum))) return false;
    if ((n == sizeof(*desktop) || n == 428) &&
        (boot->profile != PROFILE_DESKTOP ||
        !record_checksum(desktop, offsetof(install_desktop_source_t, checksum), desktop->checksum))) return false;
    *length = n;
    return !digest || !blake2b256(digest, data, n);
}

#ifdef __cplusplus
}
#endif
#endif
