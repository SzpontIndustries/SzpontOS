#define _POSIX_C_SOURCE 200809L
#include "install_boot.h"
#include "install_crc32.h"
#include <crypt.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef LIVE_ROOT
#define LIVE_ROOT ""
#endif
#define BOOT_DIR LIVE_ROOT "/szpontinstall"
#define INVENTORY BOOT_DIR "/inventory"

enum { KERNEL, LOADER, RESCUE };
enum { HEADER = 16, RECORD = 40, CHUNK = 16384 };

static const struct {
    char name[32];
    const char *source, *destination;
} assets[INSTALL_BOOT_FILES] = {
    [KERNEL] = {"szpontos-kernel", BOOT_DIR "/szpontos-kernel", "boot/szpontos-kernel"},
    [LOADER] = {"BOOTX64.EFI", BOOT_DIR "/BOOTX64.EFI", "EFI/BOOT/BOOTX64.EFI"},
    [RESCUE] = {"initramfs.tar", BOOT_DIR "/initramfs.tar", "boot/initramfs.tar"},
};

typedef struct {
    int fd;
    uint32_t size, crc;
    uint8_t *snapshot;
} source_t;

struct install_boot {
    uint8_t identity[INSTALL_BOOT_FILES][32];
    source_t sources[INSTALL_BOOT_FILES];
    esp_file_t files[INSTALL_BOOT_FILES];
};

static int fail(const char *path, const char *reason) {
    fprintf(stderr, "szpontinstall: %s: %s\n", path, reason);
    return -1;
}

static uint32_t le32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int open_source(source_t *s, const char *path) {
    struct stat st;
    if (lstat(path, &st)) return fail(path, strerror(errno));
    if (!S_ISREG(st.st_mode)) return fail(path, "expected a regular file, not a link or special file");
    s->fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (s->fd < 0) return fail(path, strerror(errno));
    if (fstat(s->fd, &st) || !S_ISREG(st.st_mode) || st.st_size != (off_t)s->size) {
        close(s->fd);
        s->fd = -1;
        return fail(path, "unexpected file type or length");
    }
    return 0;
}

static int read_at(void *source, uint64_t offset, uint8_t *buf, size_t len) {
    source_t *s = source;
    if (offset > s->size || len > s->size - offset) return -1;
    if (s->snapshot) {
        memcpy(buf, s->snapshot + offset, len);
        return 0;
    }
    while (len) {
        size_t n = len < CHUNK ? len : CHUNK;
        ssize_t got = pread(s->fd, buf, n, (off_t)offset);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        buf += got;
        offset += got;
        len -= got;
    }
    return 0;
}

static int inventory(install_boot_t *boot) {
    uint8_t data[HEADER + INSTALL_BOOT_FILES * RECORD];
    source_t inv = {.size = sizeof(data)};
    if (open_source(&inv, INVENTORY)) return -1;
    int rc = read_at(&inv, 0, data, sizeof(data));
    if (close(inv.fd) || rc) return fail(INVENTORY, "cannot read inventory");
    if (memcmp(data, "SZBOOT01", 8) || le32(data + 8) != INSTALL_BOOT_FILES)
        return fail(INVENTORY, "invalid SZBOOT01 magic or record count");
    if (le32(data + 12) != install_crc32(0, data + HEADER, sizeof(data) - HEADER))
        return fail(INVENTORY, "record CRC32 mismatch");

    /* Match make_initramfs.py: reserve 4 MiB for metadata and configuration. */
    uint64_t remaining = (512 - 4) * 1024 * 1024;
    for (unsigned i = 0; i < INSTALL_BOOT_FILES; i++) {
        const uint8_t *record = data + HEADER + i * RECORD;
        unsigned j = 0;
        while (j < INSTALL_BOOT_FILES && memcmp(record, assets[j].name, 32)) j++;
        if (j == INSTALL_BOOT_FILES) return fail(INVENTORY, "unknown asset name or invalid padding");
        source_t *s = &boot->sources[j];
        if (s->size) return fail(INVENTORY, "duplicate asset name");
        s->size = le32(record + 32);
        s->crc = le32(record + 36);
        if (!s->size) return fail(assets[j].source, "zero size in inventory");
        uint64_t rounded = ((uint64_t)s->size + 4095) & ~(uint64_t)4095;
        if (rounded > remaining) return fail(INVENTORY, "assets exceed ESP budget");
        remaining -= rounded;
    }
    return 0;
}

static int verify(source_t *s, unsigned index, const uint8_t expected[32]) {
    const char *path = assets[index].source;
    if (open_source(s, path)) return -1;
    uint8_t *data = malloc(s->size);
    if (!data || read_at(s, 0, data, s->size)) {
        free(data);
        return fail(path, "cannot snapshot boot file");
    }
    s->snapshot = data;
    uint32_t crc = 0;
    for (uint32_t offset = 0; offset < s->size;) {
        size_t n = s->size - offset;
        if (n > CHUNK) n = CHUNK;
        const uint8_t *buf = data + offset;
        if (!offset && index == KERNEL && (n < 64 || memcmp(buf, "\177ELF\2\1", 6) ||
                                          memcmp(buf + 18, "\x3e\0", 2)))
            return fail(path, "invalid x86_64 kernel ELF");
        if (!offset && index == LOADER) {
            uint8_t pe[94];
            if (n < 64 || memcmp(buf, "MZ", 2) || read_at(s, le32(buf + 60), pe, sizeof(pe)) ||
                memcmp(pe, "PE\0\0\x64\x86", 6) || memcmp(pe + 24, "\x0b\x02", 2) ||
                memcmp(pe + 92, "\x0a\0", 2)) return fail(path, "invalid x86_64 EFI application");
        }
        crc = install_crc32(crc, buf, n);
        offset += n;
    }
    if (crc != s->crc) return fail(path, "asset CRC32 mismatch");
    uint8_t digest[32];
    if (blake2b256(digest, data, s->size) || memcmp(digest, expected, sizeof(digest)))
        return fail(path, "boot asset identity mismatch");
    return 0;
}

bool install_boot_bind(const install_boot_t *boot, layout_t plan, const uint8_t *metadata,
                       unsigned profile, install_binding_t *binding) {
    if (!boot || !install_layout_valid(plan) || profile > 1) return false;
    *binding = (install_binding_t){.version = "SZBIND01", .profile = profile};
    memcpy(binding->assets, boot->identity, sizeof(binding->assets));
    size_t bytes = (plan.usable_start + plan.total - plan.usable_end) * plan.sector;
    return !blake2b256(binding->gpt, metadata, bytes) &&
           !blake2b256(binding->checksum, binding, offsetof(install_binding_t, checksum));
}

void install_boot_release(install_boot_t *boot) {
    if (!boot) return;
    for (unsigned i = 0; i < INSTALL_BOOT_FILES; i++) {
        free(boot->sources[i].snapshot);
        if (boot->sources[i].fd >= 0) close(boot->sources[i].fd);
    }
    free(boot);
}

const esp_file_t *install_boot_files(const install_boot_t *boot) {
    return boot->files;
}

install_boot_t *install_boot_load(void) {
    struct stat st;
    if (lstat(BOOT_DIR, &st) || !S_ISDIR(st.st_mode)) {
        fail(BOOT_DIR, "missing or invalid boot source directory");
        return NULL;
    }
    install_boot_t *boot = calloc(1, sizeof(*boot));
    if (!boot) {
        fail(INVENTORY, "out of memory");
        return NULL;
    }
    for (unsigned i = 0; i < INSTALL_BOOT_FILES; i++) boot->sources[i].fd = -1;
    if (inventory(boot)) goto error;
    source_t id = {.size = sizeof(boot->identity)};
    if (open_source(&id, BOOT_DIR "/boot.id")) goto error;
    int rc = read_at(&id, 0, (uint8_t *)boot->identity, id.size);
    if (close(id.fd) || rc) goto error;
    for (unsigned i = 0; i < INSTALL_BOOT_FILES; i++) {
        source_t *s = &boot->sources[i];
        if (verify(s, i, boot->identity[i])) goto error;
        boot->files[i] = (esp_file_t){assets[i].destination, s->size, read_at, s};
    }
    return boot;
error:
    install_boot_release(boot);
    return NULL;
}
