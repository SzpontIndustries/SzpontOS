#define _POSIX_C_SOURCE 200809L
#include <SzpontInstall/install_fat32.h>
#include "install_io.h"
#include "install_bios.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { RESERVED = 32, BACKUP = 6, SERIAL = 67, CLUSTER_BYTES = 4096 };

static unsigned reserved(layout_t p) {
    return p.options.bios ? BIOS_RESERVED : RESERVED;
}

fat32_result_t install_fat32_geometry(layout_t p, fat32_geometry_t *out) {
    layout_t expected;
    if (!out || install_plan_layout(p.sector, p.total, p.options, &expected) || p.total > INT64_MAX / p.sector ||
        p.usable_start != expected.usable_start || p.usable_end != expected.usable_end ||
        p.esp_start != expected.esp_start || p.root_end != expected.root_end || p.home_end != expected.home_end ||
        p.root_start <= p.esp_start || p.root_start >= p.root_end)
        return FAT32_INVALID_PLAN;

    uint64_t sectors = p.root_start - p.esp_start;
    if (sectors <= reserved(p) || sectors > UINT32_MAX) return FAT32_INVALID_PLAN;
    /* On 4Kn even two sectors per cluster would fall below 65525 clusters.
     * Solve F * entries >= (sectors - reserved - 2F) / spc + 2, rounding
     * up to a whole FAT sector, then count only complete data clusters. */
    uint64_t spc = CLUSTER_BYTES / p.sector;
    uint64_t divisor = spc * (p.sector / 4) + 2;
    uint64_t fat = (sectors - reserved(p) + 2 * spc + divisor - 1) / divisor;
    uint64_t data = reserved(p) + 2 * fat;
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
    le16(b + 14, reserved(p));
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
    le32(b + SERIAL, serial);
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

    if (p.options.bios) install_bios_stage2(b);
    uint8_t *fat = b + reserved(p) * p.sector;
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

/* The fresh volume permits a single contiguous allocation. Each directory
 * occupies one cluster, with at most ten 32-byte entries including LFNs. */
enum { ROOT_DIR = 2, EFI_DIR, EFI_BOOT_DIR, BOOT_DIR, LIMINE_DIR, FIRST_FILE };
static const struct {
    const char *path, *alias, *long_name;
    unsigned parent;
} required[] = {
    {"EFI/BOOT/BOOTX64.EFI", "BOOTX64 EFI", NULL, EFI_BOOT_DIR},
    {"boot/szpontos-kernel", "SZPONT~1   ", "szpontos-kernel", BOOT_DIR},
    {"boot/initramfs.tar", "INITRA~1TAR", "initramfs.tar", BOOT_DIR},
    {"boot/limine/limine.conf", "LIMINE~1CON", "limine.conf", LIMINE_DIR},
    {"boot/limine/limine-bios.sys", "LIMINE~1SYS", "limine-bios.sys", LIMINE_DIR}
};
enum { FILE_COUNT = sizeof(required) / sizeof(required[0]) };

/* Ship the BIOS runtime with its matching bootstrap, independent of the
 * live filesystem. It goes through the same FAT allocation and readback. */
__asm__(".pushsection .rodata\n.balign 4\n"
        "bios_sys_size: .long bios_sys_end - bios_sys\n"
        "bios_sys: .incbin \"limine-bin/limine-bios.sys\"\n"
        "bios_sys_end:\n.popsection");
extern const uint8_t bios_sys[];
extern const uint32_t bios_sys_size;

static int read_bios(void *source, uint64_t offset, uint8_t *buf, size_t len) {
    (void)source;
    if (offset > bios_sys_size || len > bios_sys_size - offset) return -1;
    memcpy(buf, bios_sys + offset, len);
    return 0;
}

typedef struct {
    esp_file_t file;
    uint32_t first, end;
} extent_t;

static esp_result_t allocate_files(const esp_file_t *files, size_t count, uint32_t clusters, bool bios,
                                   extent_t extents[FILE_COUNT]) {
    if (!files || count != FILE_COUNT - 1) return ESP_INVALID_FILES;
    esp_file_t inputs[FILE_COUNT];
    memcpy(inputs, files, count * sizeof(*files));
    if (bios) {
        inputs[count] = (esp_file_t){required[count].path, bios_sys_size, read_bios, NULL};
        ++count;
    } else extents[count] = (extent_t){0};
    uint32_t next = FIRST_FILE;
    for (size_t i = 0; i < count; ++i) {
        size_t j = 0;
        while (j < count && (!inputs[j].path || strcmp(inputs[j].path, required[i].path))) ++j;
        if (j == count || !inputs[j].read_at || !inputs[j].size || inputs[j].size > UINT32_MAX)
            return ESP_INVALID_FILES;
        uint64_t n = 1 + (inputs[j].size - 1) / CLUSTER_BYTES;
        if (n > clusters + 2 - next) return ESP_NO_SPACE;
        extents[i] = (extent_t){inputs[j], next, next + n};
        next += n;
    }
    return ESP_OK;
}

esp_result_t install_esp_validate(const fat32_context_t *ctx, const esp_file_t *files, size_t count) {
    fat32_geometry_t g;
    extent_t extents[FILE_COUNT];
    if (!ctx || install_fat32_geometry(ctx->plan, &g) != FAT32_OK) return ESP_INVALID_TARGET;
    return allocate_files(files, count, g.clusters, ctx->plan.options.bios, extents);
}

static uint8_t *entry(uint8_t *at, const char *alias, uint32_t cluster, uint32_t size) {
    memcpy(at, alias, 11);
    at[11] = size ? 0x20 : 0x10;
    le16(at + 20, cluster >> 16);
    le16(at + 26, cluster);
    le32(at + 28, size);
    return at + 32;
}

/* Only the fixed ASCII names above. An exact multiple of 13 UTF-16 units
 * has no terminator; partial final slots have a NUL then 0xffff padding. */
static uint8_t *long_entries(uint8_t *at, const char *name, const char *alias) {
    static const uint8_t offsets[] = {1,3,5,7,9,14,16,18,20,22,24,28,30};
    uint8_t sum = 0;
    for (unsigned i = 0; i < 11; ++i) sum = (sum >> 1) + ((sum & 1) << 7) + alias[i];
    size_t len = strlen(name), slots = (len + 12) / 13;
    for (size_t slot = slots; slot; --slot, at += 32) {
        at[0] = slot | (slot == slots ? 0x40 : 0);
        at[11] = 0x0f;
        at[13] = sum;
        for (unsigned i = 0; i < 13; ++i) {
            size_t index = (slot - 1) * 13 + i;
            le16(at + offsets[i], index < len ? name[index] : index == len ? 0 : 0xffff);
        }
    }
    return at;
}

static void populate_metadata(uint8_t *buf, layout_t p, fat32_geometry_t g, const extent_t *extents) {
    uint8_t *fat = buf + reserved(p) * p.sector;
    size_t fat_bytes = g.fat_sectors * p.sector;
    uint8_t *root = fat + 2 * fat_bytes;
    uint8_t *cursor[FIRST_FILE] = {[ROOT_DIR] = root};
    static const unsigned parents[] = {ROOT_DIR, EFI_DIR, ROOT_DIR, BOOT_DIR};
    static const char names[][12] = {"EFI        ", "BOOT       ", "BOOT       ", "LIMINE     "};
    for (unsigned c = EFI_DIR; c < FIRST_FILE; ++c) {
        unsigned parent = parents[c - EFI_DIR];
        if (c == BOOT_DIR || c == LIMINE_DIR) cursor[parent][12] = 8; /* lowercase base */
        cursor[parent] = entry(cursor[parent], names[c - EFI_DIR], c, 0);
        uint8_t *dir = root + (c - ROOT_DIR) * CLUSTER_BYTES;
        entry(dir, ".          ", c, 0);
        cursor[c] = entry(dir + 32, "..         ", parent == ROOT_DIR ? 0 : parent, 0);
        le32(fat + 4 * c, 0x0fffffff);
    }
    size_t count = p.options.bios ? FILE_COUNT : FILE_COUNT - 1;
    for (size_t i = 0; i < count; ++i) {
        const extent_t *e = &extents[i];
        unsigned parent = required[i].parent;
        uint8_t *at = cursor[parent];
        if (required[i].long_name) at = long_entries(at, required[i].long_name, required[i].alias);
        cursor[parent] = entry(at, required[i].alias, e->first, e->file.size);
        for (uint32_t c = e->first; c < e->end; ++c)
            le32(fat + 4 * c, c + 1 == e->end ? 0x0fffffff : c + 1);
    }
    memcpy(fat + fat_bytes, fat, fat_bytes);
    uint32_t next = extents[count - 1].end, remaining = g.clusters + 2 - next;
    uint8_t *info = buf + p.sector;
    le32(info + 488, remaining);
    le32(info + 492, remaining ? next : UINT32_MAX);
    memcpy(info + BACKUP * p.sector, info, p.sector);
}

static esp_result_t stream_files(int fd, off_t root, const extent_t *extents, int verify,
                                 const char **mismatch) {
    uint8_t block[CLUSTER_BYTES];
    esp_result_t result = ESP_OK;
    for (size_t i = 0; i < FILE_COUNT && extents[i].file.size; ++i) {
        const esp_file_t *f = &extents[i].file;
        off_t start = root + (extents[i].first - ROOT_DIR) * (uint64_t)CLUSTER_BYTES;
        for (uint64_t offset = 0; offset < f->size; offset += sizeof(block)) {
            size_t n = f->size - offset;
            if (n > sizeof(block)) n = sizeof(block);
            if (f->read_at(f->source, offset, block, n)) return ESP_SOURCE_READ;
            if (n < sizeof(block)) memset(block + n, 0, sizeof(block) - n);
            if (verify) {
                int rc = install_verify(fd, start + offset, block, sizeof(block));
                if (rc < 0) return ESP_READ;
                if (rc && result == ESP_OK) {
                    if (mismatch) *mismatch = required[i].path;
                    result = ESP_MISMATCH;
                }
            } else if (install_write_exact(fd, start + offset, block, sizeof(block))) return ESP_WRITE;
        }
    }
    return result;
}

typedef struct {
    fat32_geometry_t geometry;
    extent_t extents[FILE_COUNT];
    off_t base, root;
    size_t len;
    uint8_t *metadata;
} esp_plan_t;

static esp_result_t plan_esp(layout_t p, const esp_file_t *files, size_t count, esp_plan_t *out) {
    if (install_fat32_geometry(p, &out->geometry) != FAT32_OK) return ESP_INVALID_TARGET;
    size_t len = out->geometry.metadata_sectors * p.sector;
    size_t extra = (FIRST_FILE - EFI_DIR) * CLUSTER_BYTES;
    if (len > SIZE_MAX - extra) return ESP_NO_SPACE;
    out->base = p.esp_start * p.sector;
    out->root = out->base + len - CLUSTER_BYTES;
    out->len = len + extra;
    return allocate_files(files, count, out->geometry.clusters, p.options.bios, out->extents);
}

static esp_result_t prepare_metadata(esp_plan_t *out, layout_t p, const uint8_t serial[4]) {
    out->metadata = calloc(1, out->len);
    if (!out->metadata) return ESP_NO_MEMORY;
    /* Only the serial varies. Require the backup to match the primary. */
    generate(out->metadata, p, out->geometry, 0);
    memcpy(out->metadata + SERIAL, serial, 4);
    memcpy(out->metadata + BACKUP * p.sector + SERIAL, serial, 4);
    populate_metadata(out->metadata, p, out->geometry, out->extents);
    return ESP_OK;
}

/* Compare all directory slots and both FATs before replaying the sources.
 * No offset or transfer length comes from the volume being inspected. */
static esp_result_t compare_esp(int fd, const esp_plan_t *plan, const char **mismatch) {
    /* A damaged BPB must not hide an I/O error later in the write set. */
    bool damaged = false;
    for (size_t at = 0; at < plan->len; at += CLUSTER_BYTES) {
        size_t n = plan->len - at;
        if (n > CLUSTER_BYTES) n = CLUSTER_BYTES;
        int rc = install_verify(fd, plan->base + at, plan->metadata + at, n);
        if (rc < 0) return ESP_READ;
        if (rc) damaged = true;
    }
    esp_result_t files = stream_files(fd, plan->root, plan->extents, 1, damaged ? NULL : mismatch);
    return damaged && files == ESP_OK ? ESP_MISMATCH : files;
}

struct esp_image {
    layout_t layout;
    esp_plan_t plan;
};

esp_result_t install_esp_prepare_image(layout_t p, uint32_t serial, const esp_file_t *files,
                                       size_t count, esp_image_t **out) {
    esp_image_t *image = calloc(1, sizeof(*image));
    if (!image) return ESP_NO_MEMORY;
    image->layout = p;
    esp_plan_t *plan = &image->plan;
    esp_result_t rc = plan_esp(p, files, count, plan);
    if (!rc) {
        uint8_t id[4];
        le32(id, serial);
        rc = prepare_metadata(plan, p, id);
    }
    if (rc) free(image);
    else *out = image;
    return rc;
}

void install_esp_release_image(esp_image_t *image) {
    if (image) free(image->plan.metadata);
    free(image);
}

esp_result_t install_esp_write_image(int fd, const esp_image_t *image) {
    if (install_check_target(fd, image->layout, 1) != TARGET_OK) return ESP_RESERVATION_FAILED;
    const esp_plan_t *plan = &image->plan;
    size_t sector = image->layout.sector;
    esp_result_t rc = stream_files(fd, plan->root, plan->extents, 0, NULL);
    if (rc) return rc;
    /* Publish the primary BPB only after both FATs and all files are durable. */
    for (size_t at = sector; at < plan->len;) {
        size_t n = plan->len - at;
        if (n > CLUSTER_BYTES) n = CLUSTER_BYTES;
        if (install_write_exact(fd, plan->base + at, plan->metadata + at, n)) return ESP_WRITE;
        at += n;
    }
    if (install_sync(fd)) return ESP_SYNC;
    if (install_write_exact(fd, plan->base, plan->metadata, sector)) return ESP_WRITE;
    return ESP_OK;
}

esp_result_t install_esp_sync_image(int fd, const esp_image_t *image) {
    if (install_sync(fd)) return ESP_SYNC;
    /* install_esp_verify derives the serial from the BPB. Also check it
     * against the prepared volume, even if both copies changed together. */
    int rc = install_verify(fd, image->plan.base, image->plan.metadata, image->layout.sector);
    return rc < 0 ? ESP_READ : rc ? ESP_MISMATCH : ESP_OK;
}

esp_result_t install_esp_verify(int fd, layout_t p, const esp_file_t *files,
                                size_t count, const char **mismatch) {
    if (!mismatch) return ESP_INVALID_TARGET;
    *mismatch = NULL;
    int flags;
    do flags = fcntl(fd, F_GETFL); while (flags < 0 && errno == EINTR);
    if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY) return ESP_INVALID_TARGET;

    esp_plan_t plan;
    esp_result_t result = plan_esp(p, files, count, &plan);
    if (result != ESP_OK) return result;
    uint8_t bpb[CLUSTER_BYTES];
    ssize_t n;
    do n = pread(fd, bpb, p.sector, plan.base); while (n < 0 && errno == EINTR);
    if (n != (ssize_t)p.sector) return ESP_READ;
    result = prepare_metadata(&plan, p, bpb + SERIAL);
    if (result != ESP_OK) return result;
    result = compare_esp(fd, &plan, mismatch);
    free(plan.metadata);
    return result;
}

static esp_result_t populate(int fd, const fat32_context_t *ctx, const esp_file_t *files,
                             size_t count, int disk) {
    if (!ctx) return ESP_INVALID_TARGET;
    layout_t p = ctx->plan;
    esp_plan_t plan;
    esp_result_t result = plan_esp(p, files, count, &plan);
    if (result != ESP_OK) return result;
    install_target_t target = install_check_target(fd, p, disk);
    if (target == TARGET_RESERVATION) return ESP_RESERVATION_FAILED;
    if (target != TARGET_OK) return ESP_INVALID_TARGET;
    off_t base = plan.base, root = plan.root;
    int rc = install_verify(fd, base, ctx->metadata, ctx->len);
    if (rc) return rc < 0 ? ESP_READ : ESP_NOT_EMPTY;
    result = prepare_metadata(&plan, p, ctx->metadata + SERIAL);
    if (result != ESP_OK) return result;
    size_t extra = plan.len - ctx->len;
    const uint8_t *expected = plan.metadata;
    result = stream_files(fd, root, plan.extents, 0, NULL);
    if (result != ESP_OK) goto done;
    /* Publish the root last. Leave both boot sectors untouched. */
    size_t fat = reserved(p) * p.sector;
    size_t info = (BACKUP + 1) * p.sector;
    if (install_write_exact(fd, base + ctx->len, expected + ctx->len, extra) ||
        install_write_exact(fd, base + fat, expected + fat, ctx->len - CLUSTER_BYTES - fat) ||
        install_write_exact(fd, base + info, expected + info, p.sector) ||
        install_write_exact(fd, base + p.sector, expected + p.sector, p.sector) ||
        install_write_exact(fd, root, expected + ctx->len - CLUSTER_BYTES, CLUSTER_BYTES))
        result = ESP_WRITE;
    else if (install_sync(fd)) result = ESP_SYNC;
    else result = compare_esp(fd, &plan, NULL);
done:
    free(plan.metadata);
    return result;
}

esp_result_t install_esp_populate(int fd, const fat32_context_t *ctx,
                                  const esp_file_t *files, size_t count) {
    return populate(fd, ctx, files, count, 0);
}

esp_result_t install_esp_populate_disk(int fd, const fat32_context_t *ctx,
                                       const esp_file_t *files, size_t count) {
    return populate(fd, ctx, files, count, 1);
}
