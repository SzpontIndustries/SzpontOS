#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <SzpontInstall/install_ext2.h>
#include "install_io.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { BLOCK = INSTALL_EXT2_BLOCK, GROUP = INSTALL_EXT2_GROUP, DESC = 32,
       INODES_PER_BLOCK = BLOCK / INSTALL_EXT2_INODE, RESERVED_INODES = 10 };

static int has_super(uint32_t group) {
    if (group <= 1) return 1;
    for (uint32_t base = 3; base <= 7; base += 2) {
        uint32_t n = group;
        while (n % base == 0) n /= base;
        if (n == 1) return 1;
    }
    return 0;
}

static ext2_group_t group_info(ext2_geometry_t g, uint32_t i) {
    uint32_t first = i * GROUP, blocks = g.blocks - first;
    if (blocks > GROUP) blocks = GROUP;
    uint32_t prefix = has_super(i) ? 1 + g.descriptor_blocks : 0;
    uint32_t bitmap = first + prefix;
    return (ext2_group_t){
        .super_offset = prefix ? (uint64_t)first * BLOCK + (i ? 0 : 1024) : UINT64_MAX,
        .first = first, .blocks = blocks, .block_bitmap = bitmap,
        .inode_bitmap = bitmap + 1, .inode_table = bitmap + 2,
        .free_blocks = blocks - prefix - 2 - g.inode_table_blocks - (i == 0),
        .free_inodes = g.inodes_per_group - (i ? 0 : RESERVED_INODES)
    };
}

ext2_result_t install_ext2_size(uint64_t bytes, ext2_geometry_t *out) {
    uint64_t blocks = bytes / BLOCK;
    if (blocks > UINT32_MAX) return EXT2_OVERFLOW;
    if (!out || bytes % BLOCK || !blocks) return EXT2_INVALID_GEOMETRY;

    ext2_geometry_t g = {.blocks = blocks, .groups = (blocks + GROUP - 1) / GROUP};
    g.descriptor_blocks = (g.groups * DESC + BLOCK - 1) / BLOCK;
    /* One inode per 16 KiB, rounded up to whole table blocks per group. */
    uint32_t divisor = 4 * INODES_PER_BLOCK * g.groups;
    g.inode_table_blocks = (blocks + divisor - 1) / divisor;
    g.inodes_per_group = g.inode_table_blocks * INODES_PER_BLOCK;
    /* Only the final group can be short. Require space for data as well. */
    uint32_t last = g.groups - 1;
    uint32_t overhead = 2 + g.inode_table_blocks + (has_super(last) ? 1 + g.descriptor_blocks : 0);
    if (blocks - last * GROUP <= overhead) return EXT2_INVALID_GEOMETRY;
    for (uint32_t i = 0; i < g.groups; ++i) {
        ext2_group_t group = group_info(g, i);
        g.free_blocks += group.free_blocks;
        g.free_inodes += group.free_inodes;
    }
    *out = g;
    return EXT2_OK;
}

static ext2_result_t partition_geometry(layout_t p, bool home, ext2_geometry_t *out) {
    if (p.sector && p.total > INT64_MAX / p.sector) return EXT2_OVERFLOW;
    if (!install_layout_valid(p) || (home && !p.home_end)) return EXT2_INVALID_PLAN;
    uint64_t bytes = (home ? p.home_end - p.root_end : p.root_end - p.root_start) * p.sector;
    ext2_result_t rc = install_ext2_size(bytes, out);
    /* A tiny final group may not fit its own inode table and backup GDT.
     * Leave only that tail outside the filesystem, preserving GPT alignment. */
    if (rc == EXT2_INVALID_GEOMETRY && bytes % (GROUP * BLOCK))
        rc = install_ext2_size(bytes - bytes % (GROUP * BLOCK), out);
    return rc;
}

ext2_result_t install_ext2_geometry(layout_t p, ext2_geometry_t *out) {
    return partition_geometry(p, false, out);
}

ext2_result_t install_ext2_group(ext2_geometry_t g, uint32_t index, ext2_group_t *out) {
    ext2_geometry_t expected;
    if (!out || install_ext2_size((uint64_t)g.blocks * BLOCK, &expected) != EXT2_OK ||
        index >= expected.groups || g.groups != expected.groups ||
        g.inodes_per_group != expected.inodes_per_group || g.inode_table_blocks != expected.inode_table_blocks ||
        g.descriptor_blocks != expected.descriptor_blocks || g.free_blocks != expected.free_blocks ||
        g.free_inodes != expected.free_inodes) return EXT2_INVALID_GEOMETRY;
    *out = group_info(g, index);
    return EXT2_OK;
}

static void le16(uint8_t *p, uint16_t value) {
    p[0] = value;
    p[1] = value >> 8;
}

static void le32(uint8_t *p, uint32_t value) {
    le16(p, value);
    le16(p + 2, value >> 16);
}

static void superblock(uint8_t *s, ext2_geometry_t g, uint32_t index) {
    le32(s, g.groups * g.inodes_per_group);
    le32(s + 4, g.blocks);
    le32(s + 8, install_ext2_reserved_blocks(g));
    le32(s + 12, g.free_blocks);
    le32(s + 16, g.free_inodes);
    le32(s + 24, 2); /* log block and fragment sizes relative to 1024 */
    le32(s + 28, 2);
    le32(s + 32, GROUP);
    le32(s + 36, GROUP);
    le32(s + 40, g.inodes_per_group);
    le16(s + 54, 0xffff); /* no mount count limit */
    le16(s + 56, 0xef53);
    le16(s + 58, 1); /* clean */
    le16(s + 60, 1); /* continue on errors */
    le32(s + 76, 1); /* dynamic revision */
    le32(s + 84, RESERVED_INODES + 1);
    le16(s + 88, INSTALL_EXT2_INODE);
    le16(s + 90, index);
    le32(s + 96, 2); /* filetype */
    le32(s + 100, 3); /* sparse_super | large_file */
}

/* Unavailable tail bits remain set, including in a short final group. */
static void bitmap(uint8_t *p, uint32_t total, uint32_t free_count) {
    memset(p, 0xff, BLOCK);
    for (uint32_t bit = total - free_count; bit < total; ++bit)
        p[bit / 8] &= ~(1u << (bit % 8));
}

static ext2_result_t generate_group(ext2_geometry_t g, uint32_t index, ext2_group_t group,
                                    uint8_t *out, size_t capacity) {
    size_t length = (group.inode_table - group.first) * BLOCK;
    if (!out || capacity < length) return EXT2_SHORT_BUFFER;
    if (group.super_offset != UINT64_MAX) {
        memset(out, 0, (1 + g.descriptor_blocks) * BLOCK);
        superblock(out + group.super_offset % BLOCK, g, index);
        for (uint32_t i = 0; i < g.groups; ++i) {
            uint8_t *d = out + BLOCK + i * DESC;
            ext2_group_t entry = group_info(g, i);
            le32(d, entry.block_bitmap);
            le32(d + 4, entry.inode_bitmap);
            le32(d + 8, entry.inode_table);
            le16(d + 12, entry.free_blocks);
            le16(d + 14, entry.free_inodes);
            le16(d + 16, i == 0); /* root directory */
        }
    }
    bitmap(out + length - 2 * BLOCK, group.blocks, group.free_blocks);
    bitmap(out + length - BLOCK, g.inodes_per_group, group.free_inodes);
    return EXT2_OK;
}

ext2_result_t install_ext2_generate(ext2_geometry_t g, uint32_t index, uint8_t *out, size_t capacity) {
    ext2_group_t group;
    ext2_result_t rc = install_ext2_group(g, index, &group);
    if (rc != EXT2_OK) return rc;
    return generate_group(g, index, group, out, capacity);
}

enum { CHUNK = 16 * BLOCK };

static void root_inode(uint8_t *inode, uint32_t data_block) {
    le16(inode, 0040755);
    le32(inode + 4, BLOCK);
    le16(inode + 26, 2); /* . and .. */
    le32(inode + 28, BLOCK / 512);
    le32(inode + 40, data_block);
}

static void root_entry(uint8_t *entry, uint16_t length, uint8_t dots) {
    le32(entry, 2);
    le16(entry + 4, length);
    entry[6] = dots;
    entry[7] = 2; /* EXT2_FT_DIR */
    memset(entry + 8, '.', dots);
}

static ext2_result_t transfer(int fd, off_t pos, const uint8_t *buf, size_t len, int verify) {
    if (!verify) return install_write_all(fd, pos, buf, len) ? EXT2_WRITE : EXT2_OK;
    int rc = install_verify(fd, pos, buf, len);
    return rc < 0 ? EXT2_READ : rc ? EXT2_MISMATCH : EXT2_OK;
}

/* Regenerate exactly the same ranges on each pass, saving block zero for
 * publication only after every other range has survived readback. */
static ext2_result_t metadata(int fd, off_t base, ext2_geometry_t g, const uint8_t uuid[16],
                              uint8_t *buf, uint8_t *primary, int verify) {
    for (uint32_t i = 0; i < g.groups; ++i) {
        ext2_group_t group = group_info(g, i);
        ext2_result_t rc = generate_group(g, i, group, buf, (size_t)(primary - buf));
        if (rc != EXT2_OK) return rc;
        if (group.super_offset != UINT64_MAX)
            memcpy(buf + group.super_offset % BLOCK + 104, uuid, 16);
        if (!i) memcpy(primary, buf, BLOCK);
        size_t skip = i ? 0 : BLOCK;
        size_t prefix = (group.inode_table - group.first) * BLOCK;
        off_t pos = base + (off_t)group.first * BLOCK;
        rc = transfer(fd, pos + skip, buf + skip, prefix - skip, verify);
        if (rc != EXT2_OK) return rc;
        pos += prefix;

        memset(buf, 0, CHUNK);
        if (!i) root_inode(buf + INSTALL_EXT2_INODE, group.inode_table + g.inode_table_blocks);
        size_t left = g.inode_table_blocks * BLOCK;
        while (left) {
            size_t n = left < CHUNK ? left : CHUNK;
            rc = transfer(fd, pos, buf, n, verify);
            if (rc != EXT2_OK) return rc;
            if (!i && left == g.inode_table_blocks * BLOCK)
                memset(buf + INSTALL_EXT2_INODE, 0, INSTALL_EXT2_INODE);
            left -= n;
            pos += n;
        }
        if (!i) {
            root_entry(buf, 12, 1);
            root_entry(buf + 12, BLOCK - 12, 2);
            rc = transfer(fd, pos, buf, BLOCK, verify);
            if (rc != EXT2_OK) return rc;
        }
    }
    return EXT2_OK;
}

struct ext2_context {
    layout_t plan;
    ext2_geometry_t geometry;
    uint8_t uuid[16];
    off_t base;
    size_t capacity;
    uint8_t buf[];
};

static ext2_result_t prepare(layout_t p, bool home, const uint8_t saved[16], ext2_context_t **out) {
    if (!out) return EXT2_INVALID_PLAN;
    ext2_geometry_t g;
    ext2_result_t rc = partition_geometry(p, home, &g);
    if (rc != EXT2_OK) return rc;
    uint8_t uuid[16];
    if (saved) memcpy(uuid, saved, sizeof(uuid));
    else {
        if (getentropy(uuid, sizeof(uuid))) return EXT2_ENTROPY;
        uuid[6] = (uuid[6] & 0x0f) | 0x40;
        uuid[8] = (uuid[8] & 0x3f) | 0x80;
    }
    size_t capacity = (3UL + g.descriptor_blocks) * BLOCK;
    if (capacity < CHUNK) capacity = CHUNK;
    ext2_context_t *ctx = malloc(sizeof(*ctx) + capacity + BLOCK);
    if (!ctx) return EXT2_NO_MEMORY;
    ctx->capacity = capacity;
    ctx->base = (home ? p.root_end : p.root_start) * p.sector;
    ctx->plan = p;
    ctx->geometry = g;
    memcpy(ctx->uuid, uuid, sizeof(uuid));
    *out = ctx;
    return EXT2_OK;
}

ext2_result_t install_ext2_prepare(layout_t p, ext2_context_t **out) {
    return prepare(p, false, NULL, out);
}

ext2_result_t install_ext2_resume(layout_t p, const uint8_t uuid[16], ext2_context_t **out) {
    if (!uuid || !memcmp(uuid, (uint8_t[16]){0}, 16)) return EXT2_INVALID_PLAN;
    return prepare(p, false, uuid, out);
}

ext2_result_t install_ext2_prepare_home(layout_t p, ext2_context_t **out) {
    return prepare(p, true, NULL, out);
}

void install_ext2_uuid(const ext2_context_t *ctx, uint8_t out[16]) {
    memcpy(out, ctx->uuid, 16);
}

void install_ext2_release(ext2_context_t *ctx) {
    free(ctx);
}

static ext2_result_t format_partition(int fd, ext2_context_t *ctx, int disk) {
    if (!ctx) return EXT2_INVALID_PLAN;
    layout_t p = ctx->plan;
    install_target_t target = install_check_target(fd, p, disk);
    if (!disk && target != TARGET_OK) return EXT2_INVALID_TARGET;
    switch (target) {
    case TARGET_ACCESS: return EXT2_INVALID_ACCESS;
    case TARGET_TYPE: return EXT2_INVALID_TARGET;
    case TARGET_RESERVATION: return EXT2_RESERVATION_FAILED;
    case TARGET_SIZE: return EXT2_GEOMETRY_MISMATCH;
    case TARGET_OK: break;
    }
    ext2_geometry_t g = ctx->geometry;
    uint8_t *buf = ctx->buf, *uuid = ctx->uuid;
    uint8_t *primary = buf + ctx->capacity;
    off_t base = ctx->base;
    ext2_result_t rc = metadata(fd, base, g, uuid, buf, primary, 0);
    if (rc == EXT2_OK && install_sync(fd)) rc = EXT2_SYNC;
    if (rc == EXT2_OK) rc = metadata(fd, base, g, uuid, buf, primary, 1);
    if (rc == EXT2_OK) rc = transfer(fd, base, primary, BLOCK, 0);
    if (rc == EXT2_OK && install_sync(fd)) rc = EXT2_SYNC;
    if (rc == EXT2_OK) rc = transfer(fd, base, primary, BLOCK, 1);
    if (rc == EXT2_OK) rc = metadata(fd, base, g, uuid, buf, primary, 1);
    return rc;
}

ext2_result_t install_ext2_write_prepared_disk(int fd, ext2_context_t *ctx) {
    return format_partition(fd, ctx, 1);
}

ext2_result_t install_ext2_verify_initial(int fd, layout_t p, bool home, const uint8_t uuid[16]) {
    if (!uuid || !memcmp(uuid, (uint8_t[16]){0}, 16)) return EXT2_INVALID_PLAN;
    ext2_context_t *ctx;
    ext2_result_t rc = prepare(p, home, uuid, &ctx);
    if (rc != EXT2_OK) return rc;
    uint8_t *primary = ctx->buf + ctx->capacity;
    rc = metadata(fd, ctx->base, ctx->geometry, uuid, ctx->buf, primary, 1);
    /* metadata() skips block zero: it is the formatter's last publication. */
    if (rc == EXT2_OK) rc = transfer(fd, ctx->base, primary, BLOCK, 1);
    free(ctx);
    return rc;
}

static ext2_result_t write_root(int fd, layout_t plan, int disk) {
    ext2_context_t *ctx;
    ext2_result_t rc = install_ext2_prepare(plan, &ctx);
    if (rc != EXT2_OK) return rc;
    rc = format_partition(fd, ctx, disk);
    install_ext2_release(ctx);
    return rc;
}

ext2_result_t install_ext2_write(int fd, layout_t plan) {
    return write_root(fd, plan, 0);
}

ext2_result_t install_ext2_write_disk(int fd, layout_t plan) {
    return write_root(fd, plan, 1);
}
