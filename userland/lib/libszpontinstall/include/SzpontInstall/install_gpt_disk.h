#ifndef INSTALL_GPT_DISK_H
#define INSTALL_GPT_DISK_H

#include <SzpontInstall/install_gpt.h>
#include <crypt.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline bool install_read_region(int fd, off_t at, uint8_t *out, size_t size) {
    while (size) {
        ssize_t n = pread(fd, out, size, at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || (size_t)n > size) return false;
        out += n;
        at += n;
        size -= n;
    }
    return true;
}

/* SZBIND01 covers the protective MBR and both complete GPT regions in
 * ascending LBA order, including padding but excluding the alignment gap. */
static inline bool install_gpt_digest(layout_t p, const uint8_t *metadata, uint8_t digest[32]) {
    if (!metadata || !install_layout_valid(p)) return false;
    size_t bytes = (p.usable_start + (p.total - p.usable_end)) * p.sector;
    return !blake2b256(digest, metadata, bytes);
}

static inline const char *install_read_gpt(int fd, layout_t p, uint8_t metadata[INSTALL_GPT_MAX]) {
    struct stat st;
    if (fstat(fd, &st)) return "Cannot read disk geometry";
    if (!install_layout_valid(p) || p.total > INT64_MAX / p.sector ||
        !S_ISBLK(st.st_mode) || st.st_size != (off_t)(p.total * p.sector)) return "Invalid disk geometry";
    size_t primary = p.usable_start * p.sector;
    size_t backup = (p.total - p.usable_end) * p.sector;
    if (!install_read_region(fd, 0, metadata, primary) ||
        !install_read_region(fd, p.usable_end * p.sector, metadata + primary, backup))
        return "Cannot read both GPT copies";
    return install_gpt_validate(p, metadata, primary + backup);
}

static inline bool partition_guid(char uuid[37], layout_t plan, const uint8_t *metadata, unsigned index) {
    if (index > (plan.home_end ? 2u : 1u)) return false;
    /* Unique GUID at byte 16 of each primary GPT entry, in EFI byte order. */
    const uint8_t *g = metadata + 2 * plan.sector + 128 * index + 16;
    int n = snprintf(uuid, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                     g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    static const uint8_t zero[16] = {0};
    return n == 36 && memcmp(g, zero, sizeof(zero));
}

#ifdef __cplusplus
}
#endif
#endif
