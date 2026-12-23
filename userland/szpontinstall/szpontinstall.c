/* Live installer: disk inventory, GPT planning and confirmed disk preparation. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/szpont_block.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "install_gpt_io.h"
#include "install_fat32.h"
#include "install_ext2.h"
#include "install_deploy.h"
#include "../install_commit.h"
#include "install_boot.h"

#ifndef BLOCK_ROOT
#define BLOCK_ROOT "/sys/class/block"
#endif

typedef enum { DEFAULT, LIST, PLAN, PREFLIGHT, WRITE_GPT, PREPARE_DISK, DEPLOY, INSTALL } install_mode_t;
typedef struct {
    uint8_t metadata[INSTALL_GPT_MAX];
    install_root_t root;
    bool modified;
} prepared_t;
typedef enum { ABSENT, READ_ERROR, INVALID, PRESENT } state_t;
typedef struct {
    state_t state;
    char text[64];
} attribute_t;

typedef struct device {
    char name[32], parent[32], model[41], partuuid[37];
    const char *table, *mode, *mounted;
    uint64_t partition, sector, size, start; /* zero denotes unknown */
    const struct device *disk;
    bool is_partition;
} device_t;

static attribute_t attribute(const char *name, const char *key) {
    attribute_t a = {0};
    char path[sizeof(BLOCK_ROOT) + 64];
    snprintf(path, sizeof(path), "%s/%s/%s", BLOCK_ROOT, name, key);
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0 && errno == ENOENT) return a;
    size_t len = 0;
    while (fd >= 0 && len < sizeof(a.text)) {
        ssize_t n = read(fd, a.text + len, sizeof(a.text) - len);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            close(fd);
            fd = -1;
            break;
        }
        if (!n) break;
        len += n;
    }
    if (fd < 0) {
        fprintf(stderr, "szpontinstall: cannot read %s\n", path);
        return (attribute_t){.state = READ_ERROR};
    }
    close(fd);
    if (len == sizeof(a.text)) return (attribute_t){.state = INVALID};
    if (len && a.text[len - 1] == '\n') len--;
    if (!len) return (attribute_t){.state = INVALID};
    for (size_t i = 0; i < len; i++) {
        if (a.text[i] < ' ' || a.text[i] > '~') return (attribute_t){.state = INVALID};
    }
    a.text[len] = '\0';
    a.state = PRESENT;
    return a;
}

static bool valid_name(const char *name) {
    if (!*name || *name == '.' || strlen(name) >= sizeof(((device_t *)0)->name)) return false;
    for (; *name; name++) {
        char c = *name;
        if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
            !(c >= '0' && c <= '9') && !strchr("-_.", c)) return false;
    }
    return true;
}

/* Positive, canonical decimal as emitted by sysfs. */
static uint64_t decimal(const char *s, uint64_t limit) {
    uint64_t value = 0;
    if (*s == '0') return 0;
    for (; *s; s++) {
        unsigned digit = *s - '0';
        if (digit > 9 || value > limit / 10 || (value == limit / 10 && digit > limit % 10)) return 0;
        value = value * 10 + digit;
    }
    return value;
}

static bool valid_uuid(const char *s, uint64_t number, const char *table) {
    size_t len = strlen(s);
    if (len == 11) {
        if (!number || number > 4 || s[8] != '-' || s[9] != '0' || s[10] - '0' != (int)number ||
            !strcmp(table, "gpt") || !strcmp(table, "gpt-degraded")) return false;
        len = 8; /* nonzero MBR signature */
    } else if (len != 36 || !strcmp(table, "mbr")) return false;
    bool nonzero = false;
    for (size_t i = 0; i < len; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
        } else {
            if (!strchr("0123456789abcdefABCDEF", s[i])) return false;
            if (s[i] != '0') nonzero = true;
        }
    }
    return nonzero;
}

static int visible(const struct dirent *entry) {
    if (entry->d_name[0] == '.') return 0;
    if (valid_name(entry->d_name)) return 1;
    fprintf(stderr, "szpontinstall: skipping invalid device name\n");
    return 0;
}

static const char *table_status(const char *value);

#define MAX_BLOCKS (UINT64_MAX / 512)

static void load_device(device_t *d, const char *name) {
    strcpy(d->name, name);
    attribute_t parent = attribute(name, "parent");
    attribute_t number = attribute(name, "partition");
    attribute_t start = attribute(name, "start");
    attribute_t uuid = attribute(name, "partuuid");
    /* Only confirmed absence of all four markers permits whole-disk selection. */
    d->is_partition = parent.state != ABSENT || number.state != ABSENT ||
                      start.state != ABSENT || uuid.state != ABSENT;
    attribute_t ro = attribute(name, "ro"), mounted = attribute(name, "mounted");
    d->mode = !strcmp(ro.text, "1") ? "ro" : !strcmp(ro.text, "0") ? "rw" : "access unknown";
    d->mounted = !strcmp(mounted.text, "1") ? "1" : !strcmp(mounted.text, "0") ? "0" : "unknown";
    d->size = decimal(attribute(name, "size").text, MAX_BLOCKS);
    d->sector = decimal(attribute(name, "queue/logical_block_size").text, 4096);
    if (d->sector < 512 || (d->sector & (d->sector - 1))) d->sector = 0;
    if (d->is_partition) {
        if (valid_name(parent.text)) strcpy(d->parent, parent.text);
        d->start = decimal(start.text, MAX_BLOCKS);
        /* GPT_TABLE_LIMIT / minimum entry stride; sparse indices are legal. */
        d->partition = decimal(number.text, 1024 * 1024 / 128);
        if (strlen(uuid.text) < sizeof(d->partuuid)) strcpy(d->partuuid, uuid.text);
    } else {
        attribute_t model = attribute(name, "model");
        if (strlen(model.text) < sizeof(d->model) && strspn(model.text, " ") < strlen(model.text))
            strcpy(d->model, model.text);
        d->table = table_status(attribute(name, "partition_table").text);
        if (d->sector && d->size % (d->sector / 512)) d->size = 0;
    }
}

static void validate_partition(device_t *p, const device_t *list, int count) {
    for (int i = 0; i < count; i++) {
        if (!list[i].is_partition && !strcmp(list[i].name, p->parent)) {
            p->disk = &list[i];
            break;
        }
    }
    const device_t *disk = p->disk;
    const char *table = disk ? disk->table : "unknown";
    if (!strcmp(table, "mbr") && p->partition > 4) p->partition = 0;
    if (!valid_uuid(p->partuuid, p->partition, table)) p->partuuid[0] = '\0';

    uint64_t sector = disk && disk->sector ? disk->sector : p->sector;
    if (p->sector != sector) p->sector = 0;
    if (sector && p->size % (sector / 512)) p->size = 0;
    if (sector && p->start % (sector / 512)) p->start = 0;
    uint64_t limit = disk && disk->size ? disk->size : MAX_BLOCKS;
    if (p->start >= limit || p->size >= limit || p->size > limit - p->start)
        p->start = p->size = 0;
}

static int enumerate(device_t **devices) {
    struct dirent **entries;
    int count = scandir(BLOCK_ROOT, &entries, visible, alphasort);
    if (count < 0) return -1;
    device_t *list = calloc(count, sizeof(*list));
    for (int i = 0; i < count; i++) {
        if (list) load_device(&list[i], entries[i]->d_name);
        free(entries[i]);
    }
    free(entries);
    for (int i = 0; list && i < count; i++)
        if (list[i].is_partition) validate_partition(&list[i], list, count);
    *devices = list;
    return count && !list ? -1 : count;
}

/* Both size and start count 512-byte units, even on 4Kn disks. */
static const char *iec(uint64_t blocks, char out[32]) {
    static const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    if (!blocks) return "unknown";
    unsigned long bytes = blocks * 512, scale = 1;
    int unit = 0;
    while (bytes / scale >= 1024) {
        scale *= 1024;
        unit++;
    }
    unsigned long tenths = (bytes % scale * 10 + scale / 2) / scale;
    unsigned long whole = bytes / scale + tenths / 10;
    if (tenths % 10) snprintf(out, 32, "%lu.%lu %s", whole, tenths, units[unit]);
    else snprintf(out, 32, "%lu %s", whole, units[unit]);
    return out;
}

static const char *table_status(const char *value) {
    static const char *const known[] = {
        "unrecognized", "mbr", "gpt", "gpt-degraded", "rejected", "io-error", "incomplete", "stale"
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); ++i)
        if (!strcmp(value, known[i])) return known[i];
    return "unknown";
}

static void print_device(const device_t *d) {
    char size[32], start[32];
    printf("%s/dev/%s  %s  %s  sector=", d->is_partition ? "  |- " : "", d->name,
           iec(d->size, size), d->mode);
    if (d->sector) printf("%lu B", (unsigned long)d->sector);
    else printf("unknown");
    printf("  mounted=%s", d->mounted);
    if (d->is_partition) {
        if (d->partition) printf("  partition=%lu", (unsigned long)d->partition);
        else printf("  partition=unknown");
        printf("  start=%s\n     PARTUUID=%s\n", iec(d->start, start), d->partuuid[0] ? d->partuuid : "unknown");
    } else {
        printf("  partition_table=%s  model=%s\n", d->table, d->model[0] ? d->model : "unknown");
    }
}

static int show_list(const device_t *list, int count, const char *disk) {
    bool found = false;
    for (int i = 0; i < count; i++) {
        if (list[i].is_partition || (disk && strcmp(disk + 5, list[i].name))) continue;
        found = true;
        print_device(&list[i]);
        if (!strcmp(list[i].table, "stale")) {
            puts("  Partition information is stale; reboot to rescan.");
            continue;
        }
        bool children = false;
        for (int j = 0; j < count; j++) {
            if (list[j].disk != &list[i]) continue;
            print_device(&list[j]);
            children = true;
        }
        if (!children) puts("  No partitions detected; disk contents unknown.");
    }
    if (disk && !found) {
        fprintf(stderr, "szpontinstall: disk not found: %s (use --list for whole disks)\n", disk);
        return 1;
    }
    if (!found) puts("No disks detected.");
    if (!disk) {
        for (int i = 0; i < count; i++) {
            if (list[i].is_partition && !list[i].disk) {
                puts("Parent disk unavailable:");
                print_device(&list[i]);
            }
        }
    }
    return 0;
}

static const char *plan_layout(const device_t *d, layout_t *plan) {
    if (d->is_partition) return "partition or partition markers present; select a whole disk";
    if (!strcmp(d->table, "stale")) return "stale partition table; reboot to rescan";
    if (!strcmp(d->mounted, "1")) return "disk or child partition is mounted";
    if (strcmp(d->mounted, "0")) return "unknown mount state";
    if (!strcmp(d->mode, "ro")) return "read-only disk";
    if (strcmp(d->mode, "rw")) return "unknown access mode";
    if (!strcmp(d->table, "gpt-degraded")) return "damaged GPT (gpt-degraded)";
    if (!strcmp(d->table, "rejected")) return "invalid partition metadata (rejected)";
    if (!strcmp(d->table, "io-error")) return "partition scan failed (io-error)";
    if (!strcmp(d->table, "incomplete")) return "incomplete partition scan";
    if (strcmp(d->table, "gpt") && strcmp(d->table, "mbr") && strcmp(d->table, "unrecognized"))
        return "unknown partition table status";
    if (!d->sector) return "unknown or invalid logical sector size";
    if (!d->size) return "unknown disk size or inconsistent geometry";

    return install_layout(d->sector, d->size / (d->sector / 512), plan);
}

static const char *io_error(gpt_io_result_t result) {
    switch (result) {
    case GPT_IO_OK: return NULL;
    case GPT_IO_INVALID_PLAN: return "invalid GPT plan or metadata";
    case GPT_IO_INVALID_IMAGE: return "invalid GPT image";
    case GPT_IO_INVALID_ACCESS: return "invalid disk access mode";
    case GPT_IO_INVALID_DEVICE: return "invalid block device";
    case GPT_IO_RESERVATION_FAILED: return "cannot verify disk reservation";
    case GPT_IO_GEOMETRY_MISMATCH: return "reserved disk geometry differs from plan";
    case GPT_IO_BACKUP_TABLE: return "backup GPT table write failed";
    case GPT_IO_BACKUP_HEADER: return "backup GPT header write failed";
    case GPT_IO_BACKUP_SYNC: return "backup GPT sync failed";
    case GPT_IO_PRIMARY_TABLE: return "primary GPT table write failed";
    case GPT_IO_PRIMARY_HEADER: return "primary GPT header write failed";
    case GPT_IO_MBR: return "protective MBR write failed";
    case GPT_IO_PRIMARY_SYNC: return "primary GPT sync failed";
    case GPT_IO_PRIMARY_READ: return "primary GPT/MBR verification read failed";
    case GPT_IO_PRIMARY_MISMATCH: return "primary GPT/MBR verification mismatch";
    case GPT_IO_BACKUP_READ: return "backup GPT verification read failed";
    case GPT_IO_BACKUP_MISMATCH: return "backup GPT verification mismatch";
    }
    return "unknown GPT I/O error";
}

static const char *fat32_error(fat32_result_t result) {
    switch (result) {
    case FAT32_OK: return NULL;
    case FAT32_INVALID_PLAN: return "FAT32: invalid ESP layout";
    case FAT32_CLUSTER_COUNT: return "FAT32: cluster count out of range";
    case FAT32_INVALID_TARGET: return "FAT32: invalid disk access or geometry";
    case FAT32_RESERVATION_FAILED: return "FAT32: cannot verify disk reservation";
    case FAT32_NO_MEMORY: return "FAT32: out of memory";
    case FAT32_WRITE: return "FAT32: metadata write failed";
    case FAT32_SYNC: return "FAT32: metadata sync failed";
    case FAT32_EARLY_READ: return "FAT32: metadata verification read failed before boot sector write";
    case FAT32_EARLY_MISMATCH: return "FAT32: metadata mismatch before boot sector write";
    case FAT32_BOOT_WRITE: return "FAT32: boot sector write failed";
    case FAT32_BOOT_SYNC: return "FAT32: boot sector sync failed";
    case FAT32_READ: return "FAT32: final verification read failed";
    case FAT32_MISMATCH: return "FAT32: final verification mismatch";
    }
    return "FAT32: unknown error";
}

static const char *ext2_error(ext2_result_t result) {
    switch (result) {
    case EXT2_OK: return NULL;
    case EXT2_INVALID_PLAN: return "Ext2: invalid root partition layout";
    case EXT2_INVALID_GEOMETRY: return "Ext2: invalid filesystem geometry";
    case EXT2_OVERFLOW: return "Ext2: geometry overflow";
    case EXT2_SHORT_BUFFER: return "Ext2: metadata buffer too small";
    case EXT2_INVALID_TARGET: return "Ext2: invalid disk target";
    case EXT2_INVALID_ACCESS: return "Ext2: invalid disk access mode";
    case EXT2_RESERVATION_FAILED: return "Ext2: cannot verify disk reservation";
    case EXT2_GEOMETRY_MISMATCH: return "Ext2: reserved disk geometry differs from plan";
    case EXT2_NO_MEMORY: return "Ext2: out of memory";
    case EXT2_ENTROPY: return "Ext2: cannot generate filesystem UUID";
    case EXT2_WRITE: return "Ext2: metadata write failed";
    case EXT2_SYNC: return "Ext2: metadata sync failed";
    case EXT2_READ: return "Ext2: verification read failed";
    case EXT2_MISMATCH: return "Ext2: verification mismatch";
    }
    return "Ext2: unknown error";
}

static const char *esp_error(esp_result_t result) {
    switch (result) {
    case ESP_OK: return NULL;
    case ESP_INVALID_FILES: return "ESP: invalid boot file set";
    case ESP_NO_SPACE: return "ESP: boot files exceed available space";
    case ESP_NO_MEMORY: return "ESP: out of memory";
    case ESP_INVALID_TARGET: return "ESP: invalid disk access or geometry";
    case ESP_RESERVATION_FAILED: return "ESP: cannot verify disk reservation";
    case ESP_NOT_EMPTY: return "ESP: fresh FAT32 metadata mismatch";
    case ESP_SOURCE_READ: return "ESP: boot source read failed";
    case ESP_WRITE: return "ESP: boot file or metadata write failed";
    case ESP_SYNC: return "ESP: sync failed";
    case ESP_READ: return "ESP: verification read failed";
    case ESP_MISMATCH: return "ESP: verification mismatch";
    }
    return "ESP: unknown error";
}

static bool partition_guid(char uuid[37], layout_t plan, const uint8_t *metadata, unsigned index) {
    /* Unique GUID at byte 16 of each primary GPT entry, in EFI byte order. */
    const uint8_t *g = metadata + 2 * plan.sector + 128 * index + 16;
    int n = snprintf(uuid, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                     g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    return n == 36 && valid_uuid(uuid, index + 1, "gpt");
}

typedef struct {
    char text[512];
    size_t len;
} limine_config_t;

typedef struct {
    fat32_context_t *esp;
    ext2_context_t *root;
    limine_config_t config;
    esp_file_t files[INSTALL_BOOT_FILES + 1];
    install_requirements_t requirements;
    ext2_geometry_t geometry;
    uint64_t available_blocks;
} full_prepared_t;

static int read_config(void *source, uint64_t offset, uint8_t *buf, size_t len) {
    const limine_config_t *config = source;
    if (offset > config->len || len > config->len - offset) return -1;
    memcpy(buf, config->text + offset, len);
    return 0;
}

static bool make_config(limine_config_t *config, const install_root_t *root) {
    static const char entry[] = "    protocol: limine\n    resolution: 1280x800x32\n"
                                "    kernel_path: boot():/boot/szpontos-kernel\n"
                                "    module_path: boot():/boot/initramfs.tar\n";
    int n = snprintf(config->text, sizeof(config->text),
                     "timeout: 0\nserial: yes\n\n/SzpontOS\n%s"
                     "    cmdline: root=PARTUUID=%s rootfstype=ext2 rw " INSTALL_COMMIT_OPTION "\n"
                     "\n/SzpontOS rescue\n%s    cmdline: rescue\n", entry, root->partuuid, entry);
    if (n <= 0 || (size_t)n >= sizeof(config->text)) return false;
    config->len = n;
    return true;
}

static void release_full(full_prepared_t *full) {
    install_ext2_release(full->root);
    install_fat32_release(full->esp);
}

/* Plan and construct every filesystem object in memory. This is shared by
 * preflight and the reserved write path; it performs no target I/O. */
static const char *prepare_in_memory(layout_t plan, prepared_t *prepared, bool filesystems,
                                     const install_manifest_t *manifest, const install_boot_t *boot,
                                     full_prepared_t *full) {
    memset(full, 0, sizeof(*full));
    const char *error = NULL;
    if (manifest) {
        error = ext2_error(install_ext2_geometry(plan, &full->geometry));
        if (error) return error;
        if (!install_requirements(manifest, boot != NULL, &full->requirements))
            return "invalid Ext2 requirements";
        uint64_t reserve = install_ext2_reserved_blocks(full->geometry);
        full->available_blocks = full->geometry.free_blocks > reserve
                               ? full->geometry.free_blocks - reserve : 0;
        if (!install_capacity_ok(full->requirements, full->available_blocks, full->geometry.free_inodes))
            return "system does not fit on Ext2; disk was not modified";
    }

    error = install_gpt(plan, prepared->metadata, INSTALL_GPT_MAX, getentropy);
    if (error) return error;
    if (!filesystems) return NULL;

    uint32_t serial;
    if (getentropy(&serial, sizeof(serial)) != 0) return "FAT32: cannot generate volume ID";
    error = fat32_error(install_fat32_prepare(plan, serial, &full->esp));
    if (error) return error;
    if (!partition_guid(prepared->root.partuuid, plan, prepared->metadata, 1)) return "invalid root PARTUUID";
    if (boot) {
        if (!make_config(&full->config, &prepared->root)) return "ESP: cannot generate Limine configuration";
        memcpy(full->files, install_boot_files(boot), INSTALL_BOOT_FILES * sizeof(*full->files));
        full->files[INSTALL_BOOT_FILES] =
            (esp_file_t){"boot/limine/limine.conf", full->config.len, read_config, &full->config};
        error = esp_error(install_esp_validate(full->esp, full->files, INSTALL_BOOT_FILES + 1));
        if (error) return error;
    }
    error = ext2_error(install_ext2_prepare(plan, &full->root));
    if (error) return error;
    install_ext2_uuid(full->root, prepared->root.ext2_uuid);
    return NULL;
}

static bool has_partition_nodes(const device_t *list, int count, const device_t *disk) {
    for (int i = 0; i < count; i++)
        if (list[i].is_partition && !strcmp(list[i].parent, disk->name)) return true;
    return false;
}

static void print_capacity(const full_prepared_t *full) {
    printf("Ext2 geometry: block_size=%u blocks=%u groups=%u inodes_per_group=%u\n",
           INSTALL_EXT2_BLOCK, full->geometry.blocks, full->geometry.groups, full->geometry.inodes_per_group);
    printf("Ext2 blocks: required=%lu available=%lu (excluding 5%% root reserve)\n",
           (unsigned long)full->requirements.blocks, (unsigned long)full->available_blocks);
    printf("Ext2 inodes: required=%lu available=%u\n",
           (unsigned long)full->requirements.inodes, full->geometry.free_inodes);
}

static void print_preflight_ready(const char *disk, const device_t *d, layout_t plan,
                                  const full_prepared_t *full) {
    printf("Preflight: %s\n", disk);
    printf("Disk geometry: logical_sector=%lu B capacity=%lu bytes (%lu logical sectors)\n",
           (unsigned long)d->sector, (unsigned long)(d->size * 512), (unsigned long)plan.total);
    printf("GPT plan: ESP=[%lu,%lu) root=[%lu,%lu) LBA\n",
           (unsigned long)plan.esp_start, (unsigned long)plan.root_start,
           (unsigned long)plan.root_start, (unsigned long)plan.root_end);
    print_capacity(full);
    puts("UEFI resources: valid; ESP capacity sufficient.");
    puts("Installation ready. No disk changes made.");
}

static bool published_layout(const device_t *list, int count, const char *name,
                             layout_t plan, const uint8_t *metadata) {
    const uint64_t scale = plan.sector / 512;
    const uint64_t bounds[] = {plan.esp_start, plan.root_start, plan.root_end};
    bool seen[2] = {false, false};
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (!p->disk || strcmp(p->disk->name, name)) continue;
        if (strcmp(p->disk->table, "gpt") || p->disk->size != plan.total * scale ||
            p->disk->sector != plan.sector || p->sector != plan.sector ||
            strcmp(p->mode, "rw") || p->partition < 1 || p->partition > 2) return false;
        unsigned index = p->partition - 1;
        if (seen[index] || p->start != bounds[index] * scale ||
            p->size != (bounds[index + 1] - bounds[index]) * scale) return false;

        char uuid[37];
        if (!partition_guid(uuid, plan, metadata, index) || strcmp(uuid, p->partuuid)) return false;
        seen[index] = true;
    }
    return seen[0] && seen[1];
}

/* A publication failure does not undo verified on-disk preparation. */
static const char *rescan_reserved(int fd, const char *name, layout_t plan, const uint8_t *metadata) {
    if (ioctl(fd, SZPONT_BLK_RESCAN_RESERVED, NULL) != 0)
        return errno == EEXIST ? "Existing partition nodes cannot be replaced live."
                               : "Live partition rescan failed.";
    device_t *list;
    int count = enumerate(&list);
    if (count < 0) return "Cannot rediscover partitions in SysFS.";
    bool matches = published_layout(list, count, name, plan, metadata);
    free(list);
    return matches ? NULL : "Published partitions do not match the verified GPT plan.";
}

static const char *write_reserved(int fd, const device_t *before, bool prepare, const char **reboot,
                                  prepared_t *prepared, const install_manifest_t *manifest, const install_boot_t *boot) {
    if (ioctl(fd, SZPONT_BLK_RESERVE, NULL) != 0)
        return "cannot reserve whole disk for exclusive writing";

    device_t current = {0};
    load_device(&current, before->name);
    layout_t plan;
    const char *error = plan_layout(&current, &plan);
    if (error) return error;
    /* Both plans require a writable, unmounted whole disk. Even a change
     * between two otherwise admissible tables or geometries must abort. */
    if (current.size != before->size || current.sector != before->sector ||
        strcmp(current.table, before->table) || strcmp(current.model, before->model))
        return "disk metadata changed while acquiring reservation";

    if (manifest) {
        device_t *list;
        int count = enumerate(&list);
        if (count < 0) return "cannot revalidate existing partition nodes under reservation";
        bool existing = has_partition_nodes(list, count, &current);
        free(list);
        if (existing) return "existing partition nodes; installation requires a fresh disk";
    }

    full_prepared_t full;
    error = prepare_in_memory(plan, prepared, prepare, manifest, boot, &full);
    if (error) {
        release_full(&full);
        return error;
    }
    if (prepare) puts("GPT: writing and verifying partition table...");
    /* The writer compares the plan to GET_RESERVED_INFO and fstat on fd
     * immediately before issuing the first write. */
    gpt_io_result_t result = install_gpt_write_disk(fd, plan, prepared->metadata, INSTALL_GPT_MAX);
    prepared->modified = result == GPT_IO_OK || (result >= GPT_IO_BACKUP_TABLE && result <= GPT_IO_BACKUP_MISMATCH);
    if (result != GPT_IO_OK && prepared->modified)
        fprintf(stderr, "szpontinstall: /dev/%s: possible partial GPT write; no rollback. Reboot to rescan.\n",
                before->name);
    error = io_error(result);
    if (error || !prepare) goto cleanup;

    puts("FAT32: formatting and verifying ESP...");
    error = fat32_error(install_fat32_write_prepared_disk(fd, full.esp));
    if (!error) {
        puts("Ext2: formatting and verifying root partition...");
        error = ext2_error(install_ext2_write_prepared_disk(fd, full.root));
    }
    if (!error && boot) {
        puts("ESP: installing and verifying UEFI boot files...");
        error = esp_error(install_esp_populate_disk(fd, full.esp, full.files, INSTALL_BOOT_FILES + 1));
    }
    if (error)
        fprintf(stderr, "szpontinstall: /dev/%s: GPT written; filesystems may be partially modified. "
                        "No rollback. Reboot to rescan.\n", before->name);
    else
        *reboot = rescan_reserved(fd, before->name, plan, prepared->metadata);
cleanup:
    release_full(&full);
    return error;
}

static const char *deploy_root(const char *name, layout_t plan, const prepared_t *prepared,
                               const install_manifest_t *manifest, bool commit, install_target_t *target) {
    device_t *list;
    int count = enumerate(&list);
    if (count < 0) return "cannot rediscover deployment target";
    const char *error = "stale, mounted or mismatched deployment target";
    const device_t *root = NULL;
    if (!published_layout(list, count, name, plan, prepared->metadata)) goto done;
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (!p->disk || strcmp(p->disk->name, name)) continue;
        if (strcmp(p->mounted, "0") || strcmp(p->disk->mounted, "0") || strcmp(p->disk->mode, "rw")) goto done;
        if (p->partition == 2) root = p;
    }
    if (!root) goto done;
    for (int i = 0; i < count; i++) {
        if (&list[i] != root && !strcasecmp(list[i].partuuid, root->partuuid)) {
            error = "ambiguous root PARTUUID";
            goto done;
        }
    }
    char path[40];
    snprintf(path, sizeof(path), "/dev/%s", root->name);
    printf("Root: %s PARTUUID=%s\n", path, root->partuuid);
    error = install_deploy(manifest, path, &prepared->root, commit, target) ? "deployment incomplete; disk modified" : NULL;
done:
    free(list);
    return error;
}

static int process_layout(const device_t *list, int count, const char *disk, install_mode_t mode) {
    const device_t *d = NULL;
    for (int i = 0; i < count; i++) {
        if (!strcmp(list[i].name, disk + 5)) {
            d = &list[i];
            break;
        }
    }
    layout_t p;
    const char *reboot = NULL;
    const char *error = d ? plan_layout(d, &p) : "disk not found";
    prepared_t prepared = {0};
    install_manifest_t *manifest = NULL;
    install_boot_t *boot = NULL;
    bool deploy = mode == DEPLOY || mode == INSTALL;
    bool preflight = mode == PREFLIGHT;
    install_target_t target = TARGET_UNOWNED;
    if (!error && (deploy || preflight)) {
        if (has_partition_nodes(list, count, d))
            error = "existing partition nodes; installation requires a fresh disk";
        else if (install_target_check())
            error = "private mountpoint unavailable";
        if (!error) {
            puts("Verifying live system files before disk preparation...");
            if (!(manifest = install_manifest_load())) {
                fprintf(stderr, "szpontinstall: source verification failed; target %s was not modified\n", disk);
                return 1;
            }
            if ((mode == INSTALL || preflight) && !(boot = install_boot_load()))
                error = "UEFI boot source verification failed";
        }
    }
    if (!error && deploy && install_target_create(&target))
        error = "cannot prepare private mountpoint";
    if (!error && preflight) {
        full_prepared_t full;
        error = prepare_in_memory(p, &prepared, true, manifest, boot, &full);
        if (!error) print_preflight_ready(disk, d, p, &full);
        release_full(&full);
    } else if (!error && mode != PLAN) {
        int fd = open(disk, O_RDWR);
        if (fd < 0) error = "cannot open disk for reading and writing";
        else {
            error = write_reserved(fd, d, mode != WRITE_GPT, &reboot, &prepared, manifest, boot);
            if (close(fd) < 0 && !error)
                error = mode != WRITE_GPT ? "close failed after formatting; disk modified, reboot to rescan"
                                             : "close failed after verified GPT write; reboot to rescan";
            if (!error && deploy)
                error = reboot ? reboot : deploy_root(d->name, p, &prepared, manifest, mode == INSTALL, &target);
        }
    } else if (!error) {
        error = install_gpt(p, prepared.metadata, INSTALL_GPT_MAX, getentropy);
    }
    if (install_target_release(&target) && !error) error = "private mountpoint cleanup failed";
    install_boot_release(boot);
    free(manifest);
    if (error) {
        if (preflight) {
            fprintf(stderr, "szpontinstall: Preflight refused for %s: %s; no disk changes made\n", disk, error);
            return 1;
        }
        fprintf(stderr, "szpontinstall: %s: %s\n", disk, error);
        if (mode == INSTALL)
            fprintf(stderr, "szpontinstall: %s\n", prepared.modified
                    ? "installation incomplete; disk may have been modified"
                    : "installation aborted; disk was not modified");
        return 1;
    }
    if (preflight) return 0;
    if (mode == INSTALL) {
        puts("Installation complete. UEFI boot files and Ext2 system verified.");
        return 0;
    }
    if (mode == DEPLOY) {
        puts("System deployed and verified. Boot files still need to be installed; disk is not bootable yet.");
        return 0;
    }
    if (mode == PREPARE_DISK) {
        printf("%s: disk prepared (GPT, FAT32 and Ext2 verified).\n", disk);
        if (reboot) printf("%s Reboot required before using the new partitions.\n", reboot);
        else puts("Both partitions are ready for immediate use.");
        puts("System and boot files still need to be copied. The disk is not bootable yet.");
        return 0;
    }
    if (mode == WRITE_GPT) {
        printf("%s: protective MBR and both GPT copies written and verified.\n", disk);
        puts("No filesystems created. Reboot to rescan partitions before using them.");
        return 0;
    }
    printf("GPT dry-run: %s  sector=%lu B  LBA ranges [start,end)\n", disk, d->sector);
    if (!strcmp(d->table, "unrecognized"))
        puts("Unrecognized contents; disk may contain data.");
    else
        printf("Existing valid partition table: %s. This layout would replace it.\n", d->table);
    puts("No writes. Overwrite safety has not been verified.");
    printf("PMBR + primary GPT  [0,%lu)\n", p.usable_start);
    printf("Alignment gap       [%lu,%lu)  %lu sectors\n", p.usable_start, p.esp_start,
           p.esp_start - p.usable_start);
    printf("1 ESP FAT32 (EF00)  [%lu,%lu)  512 MiB\n", p.esp_start, p.root_start);
    printf("2 Linux Ext2 (8300) [%lu,%lu)  8192 MiB  / (includes /home)\n", p.root_start, p.root_end);
    uint64_t free_lbas = p.usable_end - p.root_end;
    printf("Free after Ext2     [%lu,%lu)  %lu sectors (%lu B)\n", p.root_end, p.usable_end,
           free_lbas, free_lbas * d->sector);
    printf("Backup GPT          [%lu,%lu)\n", p.usable_end, p.total);
    return 0;
}

static void usage(FILE *stream) {
    fprintf(stream, "Usage: szpontinstall [--list] [--disk /dev/sdX] | --help\n"
                    "       szpontinstall --verify-source\n"
                    "       szpontinstall --dry-run --disk /dev/sdX\n"
                    "       szpontinstall --preflight --disk /dev/sdX\n"
                    "       szpontinstall --write-gpt --disk /dev/sdX --confirm-erase /dev/sdX\n"
                    "       szpontinstall --prepare-disk --disk /dev/sdX --confirm-erase /dev/sdX\n"
                    "       szpontinstall --deploy --disk /dev/sdX --confirm-erase /dev/sdX\n"
                    "       szpontinstall --install --disk /dev/sdX --confirm-erase /dev/sdX\n"
                    "--verify-source: verify live system files and UEFI boot assets without a disk.\n"
                    "--preflight: check UEFI installation readiness without writing or reserving the disk.\n"
                    "--install (root): erase a fresh disk and verify UEFI boot files and the live system.\n"
                    "Both paths must match exactly. Destroys data.\n"
                    "--deploy (root): erase and prepare a fresh disk, copy the live system and verify it.\n"
                    "Destroys data. Does not install a bootloader.\n"
                    "--list and --dry-run read sysfs only. No options: list and help.\n"
                    "GPT plan: 512 MiB FAT32 ESP and 8192 MiB Ext2 root. Whole disks only.\n"
                    "--write-gpt (root): both paths must match exactly. Replaces the partition table;\n"
                    "data may be lost. Writes only protective MBR and both GPT copies, no filesystems.\n"
                    "--prepare-disk (root): both paths must match exactly. Replaces GPT and formats\n"
                    "FAT32 and Ext2, destroying data. Does not copy system or boot files.\n"
                    "Partial writes cannot be rolled back. Reboot after --write-gpt or if live\n"
                    "rescan cannot verify both new partitions (including existing partition nodes).\n"
                    "Even damaged partition attributes exclude a disk. Orphans appear only in the full list.\n"
                    "unknown = missing, unreadable or invalid field; model and PARTUUID are optional.\n"
                    "Sizes and starts use 512-byte units, displayed in IEC units. Read errors go to stderr.\n"
                    "ro = read-only, rw = writable. mounted=1 includes read-only mounts and child partitions.\n"
                    "gpt-degraded = one valid copy at boot. Neither mounted=0 nor a lack of partitions\n"
                    "proves a disk is empty or safe to install on.\n"
                    "Exit: 0 success (even with unknown list fields), 1 failure or refusal, 2 invalid arguments.\n");
}

int main(int argc, char **argv) {
    const char *disk = NULL, *confirm = NULL;
    install_mode_t mode = DEFAULT;
    if (argc == 2 && !strcmp(argv[1], "--verify-source")) {
        install_manifest_t *manifest = install_manifest_load();
        if (!manifest) return 1;
        free(manifest);
        install_boot_t *boot = install_boot_load();
        if (!boot) return 1;
        install_boot_release(boot);
        puts("Live system files and UEFI boot assets verified.");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        usage(stdout);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dry-run") && mode == DEFAULT) {
            mode = PLAN;
        } else if (!strcmp(argv[i], "--preflight") && mode == DEFAULT) {
            mode = PREFLIGHT;
        } else if (!strcmp(argv[i], "--list") && mode == DEFAULT) {
            mode = LIST;
        } else if (!strcmp(argv[i], "--write-gpt") && mode == DEFAULT) {
            mode = WRITE_GPT;
        } else if (!strcmp(argv[i], "--prepare-disk") && mode == DEFAULT) {
            mode = PREPARE_DISK;
        } else if (!strcmp(argv[i], "--deploy") && mode == DEFAULT) {
            mode = DEPLOY;
        } else if (!strcmp(argv[i], "--install") && mode == DEFAULT) {
            mode = INSTALL;
        } else if (!strcmp(argv[i], "--confirm-erase") && !confirm && i + 1 < argc) {
            confirm = argv[++i];
        } else if (!strcmp(argv[i], "--disk") && !disk && i + 1 < argc &&
                   !strncmp(argv[i + 1], "/dev/", 5) && valid_name(argv[i + 1] + 5)) {
            disk = argv[++i];
        } else {
            fprintf(stderr, "szpontinstall: invalid argument: %s\n", argv[i]);
            usage(stderr);
            return 2;
        }
    }
    bool commit = mode == WRITE_GPT || mode == PREPARE_DISK || mode == DEPLOY || mode == INSTALL;
    const char *option = mode == INSTALL ? "--install" : mode == DEPLOY ? "--deploy" :
                         mode == PREPARE_DISK ? "--prepare-disk" : "--write-gpt";
    if (confirm && !commit) {
        fprintf(stderr, "szpontinstall: --confirm-erase is only valid for destructive operations\n");
        return 2;
    }
    if (commit && (!disk || !confirm || strcmp(disk, confirm))) {
        fprintf(stderr, "szpontinstall: %s requires matching --disk and --confirm-erase paths\n", option);
        return 2;
    }
    if ((mode == PREFLIGHT || mode == PLAN) && !disk) {
        fprintf(stderr, "szpontinstall: %s requires --disk /dev/sdX\n",
                mode == PREFLIGHT ? "--preflight" : "--dry-run");
        return 2;
    }
    if (commit && geteuid() != 0) {
        fprintf(stderr, "szpontinstall: %s requires root (EUID 0)\n", option);
        return 1;
    }
    device_t *devices;
    int count = enumerate(&devices);
    if (count < 0) {
        fprintf(stderr, "szpontinstall: cannot enumerate %s\n", BLOCK_ROOT);
        return 1;
    }
    int status = mode == PLAN || mode == PREFLIGHT || commit
        ? process_layout(devices, count, disk, mode) : show_list(devices, count, disk);
    free(devices);
    if (argc == 1) usage(stdout);
    return status;
}
