#include "install_fat32.h"
#include "install_io.h"
#include <stdlib.h>
#include <string.h>

enum { RESERVED = 32, BACKUP = 6, CLUSTER_BYTES = 4096 };

fat32_result_t install_fat32_geometry(layout_t p, fat32_geometry_t *out) {
    layout_t expected;
    if (!out || install_layout(p.sector, p.total, &expected) || p.total > INT64_MAX / p.sector ||
        p.usable_start != expected.usable_start || p.usable_end != expected.usable_end ||
        p.esp_start != expected.esp_start || p.root_end != expected.root_end ||
        p.root_start <= p.esp_start || p.root_start >= p.root_end)
        return FAT32_INVALID_PLAN;

    uint64_t sectors = p.root_start - p.esp_start;
    if (sectors <= RESERVED || sectors > UINT32_MAX) return FAT32_INVALID_PLAN;
    /* On 4Kn even two sectors per cluster would fall below 65525 clusters.
     * Solve F * entries >= (sectors - reserved - 2F) / spc + 2, rounding
     * up to a whole FAT sector, then count only complete data clusters. */
    uint64_t spc = CLUSTER_BYTES / p.sector;
    uint64_t divisor = spc * (p.sector / 4) + 2;
    uint64_t fat = (sectors - RESERVED + 2 * spc + divisor - 1) / divisor;
    uint64_t data = RESERVED + 2 * fat;
    if (data >= sectors) return FAT32_INVALID_PLAN;
    uint64_t clusters = (sectors - data) / spc;
    if (clusters < 65525 || clusters > 0x0fffffee) return FAT32_CLUSTER_COUNT;
    if (p.root_start != expected.root_start || clusters + 2 > fat * (p.sector / 4) ||
        data + spc > sectors || data + spc > SIZE_MAX / p.sector) return FAT32_INVALID_PLAN;
    *out = (fat32_geometry_t){sectors, spc, fat, clusters, data + spc};
    return FAT32_OK;
}

static void le16(uint8_t *p, uint16_t value) {
    p[0] = value;
    p[1] = value >> 8;
}

static void le32(uint8_t *p, uint32_t value) {
    le16(p, value);
    le16(p + 2, value >> 16);
}

/* Zero allocation supplies reserved bytes, free FAT entries and empty root. */
static void generate(uint8_t *b, layout_t p, fat32_geometry_t g, uint32_t serial) {
    memcpy(b, "\xeb\x58\x90SZPONTOS", 11);
    le16(b + 11, p.sector);
    b[13] = g.sectors_per_cluster;
    le16(b + 14, RESERVED);
    b[16] = 2;
    b[21] = 0xf8;
    le16(b + 24, 63);
    le16(b + 26, 255);
    le32(b + 28, p.esp_start);
    le32(b + 32, g.sectors);
    le32(b + 36, g.fat_sectors);
    le32(b + 44, 2); /* root cluster */
    le16(b + 48, 1); /* FSInfo */
    le16(b + 50, BACKUP);
    b[64] = 0x80;
    b[66] = 0x29;
    le32(b + 67, serial);
    memcpy(b + 71, "NO NAME    FAT32   ", 19);
    le16(b + 90, 0x18cd); /* INT 18h: no legacy bootloader */
    le16(b + 510, 0xaa55);

    uint8_t *info = b + p.sector;
    le32(info, 0x41615252);
    le32(info + 484, 0x61417272);
    le32(info + 488, g.clusters - 1);
    le32(info + 492, 3);
    le32(info + 508, 0xaa550000);
    le16(b + 2 * p.sector + 510, 0xaa55);
    memcpy(b + BACKUP * p.sector, b, 3 * p.sector);

    uint8_t *fat = b + RESERVED * p.sector;
    le32(fat, 0x0ffffff8);
    le32(fat + 4, 0x0fffffff);
    le32(fat + 8, 0x0fffffff);
    memcpy(fat + g.fat_sectors * p.sector, fat, 12);
}

struct fat32_context {
    layout_t plan;
    size_t len;
    uint8_t metadata[];
};

fat32_result_t install_fat32_prepare(layout_t p, uint32_t serial, fat32_context_t **out) {
    if (!out) return FAT32_INVALID_PLAN;
    fat32_geometry_t g;
    fat32_result_t result = install_fat32_geometry(p, &g);
    if (result != FAT32_OK) return result;
    size_t len = g.metadata_sectors * p.sector;
    if (len > SIZE_MAX - sizeof(fat32_context_t)) return FAT32_INVALID_PLAN;
    fat32_context_t *ctx = calloc(1, sizeof(*ctx) + len);
    if (!ctx) return FAT32_NO_MEMORY;
    ctx->plan = p;
    ctx->len = len;
    generate(ctx->metadata, p, g, serial);
    *out = ctx;
    return FAT32_OK;
}

void install_fat32_release(fat32_context_t *ctx) {
    free(ctx);
}

static fat32_result_t write_prepared(int fd, const fat32_context_t *ctx, int disk) {
    if (!ctx) return FAT32_INVALID_PLAN;
    layout_t p = ctx->plan;
    install_target_t target = install_check_target(fd, p, disk);
    if (target == TARGET_RESERVATION) return FAT32_RESERVATION_FAILED;
    if (target != TARGET_OK) return FAT32_INVALID_TARGET;

    size_t len = ctx->len;
    off_t at = p.esp_start * p.sector;
    const uint8_t *buf = ctx->metadata;
    fat32_result_t result = FAT32_OK;
    /* Persist and verify all other metadata before publishing the primary BPB. */
    int rc;
    if (install_write_all(fd, at + p.sector, buf + p.sector, len - p.sector)) result = FAT32_WRITE;
    else if (install_sync(fd)) result = FAT32_SYNC;
    else if ((rc = install_verify(fd, at + p.sector, buf + p.sector, len - p.sector)))
        result = rc < 0 ? FAT32_EARLY_READ : FAT32_EARLY_MISMATCH;
    else if (install_write_all(fd, at, buf, p.sector)) result = FAT32_BOOT_WRITE;
    else if (install_sync(fd)) result = FAT32_BOOT_SYNC;
    else if ((rc = install_verify(fd, at, buf, len))) result = rc < 0 ? FAT32_READ : FAT32_MISMATCH;
    return result;
}

fat32_result_t install_fat32_write_prepared_disk(int fd, const fat32_context_t *ctx) {
    return write_prepared(fd, ctx, 1);
}

static fat32_result_t format(int fd, layout_t p, uint32_t serial, int disk) {
    fat32_context_t *ctx;
    fat32_result_t result = install_fat32_prepare(p, serial, &ctx);
    if (result != FAT32_OK) return result;
    result = write_prepared(fd, ctx, disk);
    install_fat32_release(ctx);
    return result;
}

fat32_result_t install_fat32_write(int fd, layout_t p, uint32_t serial) {
    return format(fd, p, serial, 0);
}

fat32_result_t install_fat32_write_disk(int fd, layout_t p, uint32_t serial) {
    return format(fd, p, serial, 1);
}
