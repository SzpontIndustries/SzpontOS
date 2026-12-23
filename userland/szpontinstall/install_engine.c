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
#include "install_engine.h"
#include "install_inventory.h"
#include "../install_commit.h"
#include "install_boot.h"

typedef struct {
    uint8_t metadata[INSTALL_GPT_MAX];
    install_root_t root;
} prepared_t;
typedef enum { ABSENT, READ_ERROR, INVALID, PRESENT } state_t;
typedef struct {
    state_t state;
    char text[64];
} attribute_t;

typedef struct {
    void (*warning)(const char *);
    bool failed;
} inventory_read_t;

static attribute_t attribute(const char *name, const char *key, inventory_read_t *inventory) {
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
    if (fd < 0 || close(fd)) {
        inventory->failed = true;
        if (inventory->warning) inventory->warning(path);
        return (attribute_t){.state = READ_ERROR};
    }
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

bool install_valid_name(const char *name) {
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
    return strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..");
}

static const char *table_status(const char *value);

#define MAX_BLOCKS (UINT64_MAX / 512)

static void load_device(device_t *d, const char *name, inventory_read_t *inventory) {
    strcpy(d->name, name);
    attribute_t parent = attribute(name, "parent", inventory);
    attribute_t number = attribute(name, "partition", inventory);
    attribute_t start = attribute(name, "start", inventory);
    attribute_t uuid = attribute(name, "partuuid", inventory);
    /* Only confirmed absence of all four markers permits whole-disk selection. */
    d->is_partition = parent.state != ABSENT || number.state != ABSENT ||
                      start.state != ABSENT || uuid.state != ABSENT;
    attribute_t ro = attribute(name, "ro", inventory), mounted = attribute(name, "mounted", inventory);
    d->mode = !strcmp(ro.text, "1") ? "ro" : !strcmp(ro.text, "0") ? "rw" : "access unknown";
    d->mounted = !strcmp(mounted.text, "1") ? "1" : !strcmp(mounted.text, "0") ? "0" : "unknown";
    d->size = decimal(attribute(name, "size", inventory).text, MAX_BLOCKS);
    d->sector = decimal(attribute(name, "queue/logical_block_size", inventory).text, 4096);
    if (d->sector < 512 || (d->sector & (d->sector - 1))) d->sector = 0;
    if (d->is_partition) {
        if (install_valid_name(parent.text)) strcpy(d->parent, parent.text);
        d->start = decimal(start.text, MAX_BLOCKS);
        /* GPT_TABLE_LIMIT / minimum entry stride; sparse indices are legal. */
        d->partition = decimal(number.text, 1024 * 1024 / 128);
        if (strlen(uuid.text) < sizeof(d->partuuid)) strcpy(d->partuuid, uuid.text);
    } else {
        attribute_t model = attribute(name, "model", inventory);
        if (strlen(model.text) < sizeof(d->model) && strspn(model.text, " ") < strlen(model.text))
            strcpy(d->model, model.text);
        d->table = table_status(attribute(name, "partition_table", inventory).text);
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

typedef enum { INVENTORY_RELAXED, INVENTORY_STRICT, INVENTORY_BEFORE_GPT } inventory_mode_t;

/* A stale or partial scan can hide a duplicate root PARTUUID even when
 * every published child has a valid ID. Check disks before their children. */
static bool complete_identities(const device_t *list, int count, inventory_mode_t mode, const char **detail) {
    bool final = mode == INVENTORY_BEFORE_GPT;
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (p->is_partition) continue;
        const char *reason;
        if (!strcmp(p->table, "stale"))
            reason = final ? "cannot establish partition identity before GPT write"
                           : "cannot establish partition identity: stale partition table; reboot to rescan";
        else if (!strcmp(p->table, "io-error"))
            reason = final ? "cannot establish partition identity before GPT write: partition scan failed (io-error)"
                           : "cannot establish partition identity: partition scan failed (io-error)";
        else if (!strcmp(p->table, "incomplete"))
            reason = final ? "cannot establish partition identity before GPT write: incomplete partition scan"
                           : "cannot establish partition identity: incomplete partition scan";
        else continue;
        if (detail) *detail = reason;
        return false;
    }
    /* Only a known MBR parent permits a missing disk signature. */
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (p->is_partition && (!p->disk || (!p->partuuid[0] && strcmp(p->disk->table, "mbr")))) {
            if (detail) *detail = final ? "cannot establish partition identity before GPT write"
                                        : "cannot establish partition identity";
            return false;
        }
    }
    return true;
}

enum { INCOMPLETE_IDENTITY = -2 };

static int enumerate(device_t **devices, void (*warning)(const char *), inventory_mode_t mode, const char **detail) {
    bool strict = mode != INVENTORY_RELAXED;
    inventory_read_t inventory = {.warning = warning};
    struct dirent **entries;
    int count = scandir(BLOCK_ROOT, &entries, visible, alphasort);
    if (count < 0) return -1;
    device_t *list = calloc(count, sizeof(*list));
    int valid = 0;
    for (int i = 0; i < count; i++) {
        const char *name = entries[i]->d_name;
        if (!install_valid_name(name)) {
            if (warning) warning(NULL);
        } else if (list) load_device(&list[valid++], name, &inventory);
        free(entries[i]);
    }
    free(entries);
    if (strict && (valid != count || inventory.failed)) {
        free(list);
        return -1;
    }
    for (int i = 0; i < valid; i++)
        if (list[i].is_partition) validate_partition(&list[i], list, valid);
    if (strict && !complete_identities(list, valid, mode, detail)) {
        free(list);
        return INCOMPLETE_IDENTITY;
    }
    *devices = list;
    return count && !list ? -1 : valid;
}

int install_enumerate(device_t **devices, void (*warning)(const char *)) {
    return enumerate(devices, warning, INVENTORY_RELAXED, NULL);
}

static const char *table_status(const char *value) {
    static const char *const known[] = {
        "unrecognized", "mbr", "gpt", "gpt-degraded", "rejected", "io-error", "incomplete", "stale"
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); ++i)
        if (!strcmp(value, known[i])) return known[i];
    return "unknown";
}

static const char *check_disk(const device_t *d, bool inspect) {
    if (d->is_partition) return "partition or partition markers present; select a whole disk";
    if (!strcmp(d->table, "stale")) return "stale partition table; reboot to rescan";
    if (!strcmp(d->mounted, "1")) return "disk or child partition is mounted";
    if (strcmp(d->mounted, "0")) return "unknown mount state";
    if (!strcmp(d->mode, "ro")) {
        if (!inspect) return "read-only disk";
    } else if (strcmp(d->mode, "rw")) return "unknown access mode";
    if (!strcmp(d->table, "gpt-degraded")) return "damaged GPT (gpt-degraded)";
    if (!strcmp(d->table, "rejected")) return "invalid partition metadata (rejected)";
    if (!strcmp(d->table, "io-error")) return "partition scan failed (io-error)";
    if (!strcmp(d->table, "incomplete")) return "incomplete partition scan";
    if (strcmp(d->table, "gpt") && strcmp(d->table, "mbr") && strcmp(d->table, "unrecognized"))
        return "unknown partition table status";
    if (!d->sector) return "unknown or invalid logical sector size";
    if (!d->size) return "unknown disk size or inconsistent geometry";

    return NULL;
}

static const char *plan_layout(const device_t *d, layout_t *plan) {
    const char *error = check_disk(d, false);
    return error ? error : install_layout(d->sector, d->size / (d->sector / 512), plan);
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
} full_prepared_t;

static int read_config(void *source, uint64_t offset, uint8_t *buf, size_t len) {
    const limine_config_t *config = source;
    if (offset > config->len || len > config->len - offset) return -1;
    memcpy(buf, config->text + offset, len);
    return 0;
}

static bool make_config(limine_config_t *config, const char *partuuid) {
    static const char entry[] = "    protocol: limine\n    resolution: 1280x800x32\n"
                                "    kernel_path: boot():/boot/szpontos-kernel\n"
                                "    module_path: boot():/boot/initramfs.tar\n";
    int n = snprintf(config->text, sizeof(config->text),
                     "timeout: 0\nserial: yes\n\n/SzpontOS\n%s"
                     "    cmdline: root=PARTUUID=%s rootfstype=ext2 rw " INSTALL_COMMIT_OPTION "\n"
                     "\n/SzpontOS rescue\n%s    cmdline: rescue\n", entry, partuuid, entry);
    if (n <= 0 || (size_t)n >= sizeof(config->text)) return false;
    config->len = n;
    return true;
}

static bool boot_files(const install_boot_t *boot, const char *partuuid,
                       limine_config_t *config, esp_file_t *files) {
    if (!make_config(config, partuuid)) return false;
    memcpy(files, install_boot_files(boot), INSTALL_BOOT_FILES * sizeof(*files));
    files[INSTALL_BOOT_FILES] = (esp_file_t){"boot/limine/limine.conf", config->len, read_config, config};
    return true;
}

static void release_full(full_prepared_t *full) {
    install_ext2_release(full->root);
    install_fat32_release(full->esp);
}

/* Plan and construct every filesystem object in memory. This is shared by
 * preflight and the reserved write path; it performs no target I/O. */
static install_error_t prepare_in_memory(install_result_t *r, prepared_t *prepared, bool filesystems,
                                         const install_manifest_t *manifest, const install_boot_t *boot,
                                         full_prepared_t *full) {
    layout_t plan = r->plan;
    if (manifest) {
        r->cause.ext2 = install_ext2_geometry(plan, &r->geometry);
        if (r->cause.ext2 != EXT2_OK) return INSTALL_EXT2_ERROR;
        if (!install_requirements(manifest, boot != NULL, &r->requirements)) {
            r->detail = "invalid Ext2 requirements";
            return INSTALL_METADATA;
        }
        uint64_t reserve = install_ext2_reserved_blocks(r->geometry);
        r->available_blocks = r->geometry.free_blocks > reserve ? r->geometry.free_blocks - reserve : 0;
        if (!install_capacity_ok(r->requirements, r->available_blocks, r->geometry.free_inodes))
            return INSTALL_CAPACITY;
    }
    r->detail = install_gpt(plan, prepared->metadata, INSTALL_GPT_MAX, getentropy);
    if (r->detail) return INSTALL_METADATA;
    if (!filesystems) return INSTALL_OK;

    uint32_t serial;
    if (getentropy(&serial, sizeof(serial)) != 0) {
        r->detail = "FAT32: cannot generate volume ID";
        return INSTALL_METADATA;
    }
    r->cause.fat32 = install_fat32_prepare(plan, serial, &full->esp);
    if (r->cause.fat32 != FAT32_OK) return INSTALL_FAT32_ERROR;
    if (!partition_guid(prepared->root.partuuid, plan, prepared->metadata, 1)) {
        r->detail = "invalid root PARTUUID";
        return INSTALL_METADATA;
    }
    if (boot) {
        if (!boot_files(boot, prepared->root.partuuid, &full->config, full->files)) {
            r->detail = "ESP: cannot generate Limine configuration";
            return INSTALL_METADATA;
        }
        r->cause.esp = install_esp_validate(full->esp, full->files, INSTALL_BOOT_FILES + 1);
        if (r->cause.esp != ESP_OK) return INSTALL_ESP_ERROR;
    }
    r->cause.ext2 = install_ext2_prepare(plan, &full->root);
    if (r->cause.ext2 != EXT2_OK) return INSTALL_EXT2_ERROR;
    install_ext2_uuid(full->root, prepared->root.ext2_uuid);
    return INSTALL_OK;
}

static bool has_partition_nodes(const device_t *list, int count, const device_t *disk) {
    for (int i = 0; i < count; i++)
        if (list[i].is_partition && !strcmp(list[i].parent, disk->name)) return true;
    return false;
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
            (metadata && strcmp(p->mode, "rw")) || p->partition < 1 || p->partition > 2) return false;
        unsigned index = p->partition - 1;
        if (seen[index] || p->start != bounds[index] * scale ||
            p->size != (bounds[index + 1] - bounds[index]) * scale) return false;

        char uuid[37];
        if (metadata && (!partition_guid(uuid, plan, metadata, index) || strcmp(uuid, p->partuuid))) return false;
        seen[index] = true;
    }
    return seen[0] && seen[1];
}

/* A publication failure does not undo verified on-disk preparation. */
static install_publication_t rescan_reserved(int fd, const char *name, layout_t plan, const uint8_t *metadata,
                                             bool deploy) {
    if (ioctl(fd, SZPONT_BLK_RESCAN_RESERVED, NULL) != 0)
        return errno == EEXIST ? PUBLICATION_EXISTING : PUBLICATION_FAILED;
    device_t *list;
    int count = enumerate(&list, NULL, deploy ? INVENTORY_STRICT : INVENTORY_RELAXED, NULL);
    if (count < 0) return PUBLICATION_UNREADABLE;
    bool matches = published_layout(list, count, name, plan, metadata);
    free(list);
    return matches ? PUBLICATION_READY : PUBLICATION_MISMATCH;
}

static const char *select_root(install_result_t *r, const device_t *list, int count, const device_t *root) {
    for (int i = 0; i < count; i++)
        if (&list[i] != root && !strcasecmp(list[i].partuuid, root->partuuid))
            return "ambiguous root PARTUUID";
    snprintf(r->root_path, sizeof(r->root_path), "/dev/%s", root->name);
    strcpy(r->partuuid, root->partuuid);
    return NULL;
}

static const char *resolve_root(install_result_t *r, const char *name, const prepared_t *prepared) {
    device_t *list;
    const char *detail = NULL;
    int count = enumerate(&list, NULL, INVENTORY_STRICT, &detail);
    if (count == INCOMPLETE_IDENTITY) return detail;
    if (count < 0) return "cannot rediscover deployment target";
    const char *error = "stale, mounted or mismatched deployment target";
    const device_t *root = NULL;
    if (!published_layout(list, count, name, r->plan, prepared->metadata)) goto done;
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (!p->disk || strcmp(p->disk->name, name)) continue;
        if (strcmp(p->mounted, "0") || strcmp(p->disk->mounted, "0") || strcmp(p->disk->mode, "rw")) goto done;
        if (p->partition == 2) root = p;
    }
    if (root) error = select_root(r, list, count, root);
done:
    free(list);
    return error;
}

typedef struct {
    install_result_t result;
    install_progress_t progress;
    void *context;
} run_t;

static void begin(run_t *run, install_stage_t stage) {
    run->result.stage = stage;
    if (run->progress) run->progress(run->context, &run->result, 0, 0, 0);
}

static void deployment_progress(void *context, enum deploy_phase phase, uint64_t bytes,
                                unsigned completed, unsigned total) {
    run_t *run = context;
    static const install_stage_t stages[] = {
        [COPY_SYSTEM] = STAGE_COPY, [VERIFY_SYSTEM] = STAGE_VERIFY,
        [WRITE_COMMIT] = STAGE_COMMIT, [VERIFY_COMMIT] = STAGE_VERIFY_COMMIT
    };
    run->result.stage = stages[phase];
    if (run->progress) run->progress(run->context, &run->result, bytes, completed, total);
}

static install_error_t revalidate_disk(install_result_t *r, const device_t *before, const device_t *current) {
    if (!current || current->is_partition) return INSTALL_CHANGED;
    layout_t plan;
    r->detail = plan_layout(current, &plan);
    if (r->detail) return INSTALL_UNSAFE;
    if (current->size != before->size || current->sector != before->sector ||
        strcmp(current->table, before->table) || strcmp(current->model, before->model))
        return INSTALL_CHANGED;
    return INSTALL_OK;
}

/* Reservation protects the target, but other disks can publish partitions
 * while metadata is being prepared. Check the generated ID on the final pass. */
static install_error_t revalidate_inventory(install_result_t *r, const device_t *before,
                                            const prepared_t *prepared) {
    device_t *list;
    int count = enumerate(&list, NULL, prepared ? INVENTORY_BEFORE_GPT : INVENTORY_STRICT, &r->detail);
    if (count == INCOMPLETE_IDENTITY) return INSTALL_UNSAFE;
    if (count < 0) {
        if (!prepared) return INSTALL_ENUMERATION;
        r->detail = "cannot enumerate block devices before GPT write";
        return INSTALL_UNSAFE;
    }
    const device_t *current = NULL;
    for (int i = 0; i < count; i++)
        if (!strcmp(list[i].name, before->name)) current = &list[i];
    install_error_t error = has_partition_nodes(list, count, before) ? INSTALL_EXISTING_NODES
                                                                    : revalidate_disk(r, before, current);
    if (!error && prepared) {
        for (int i = 0; i < count; i++) {
            if (list[i].is_partition && !strcasecmp(list[i].partuuid, prepared->root.partuuid)) {
                r->detail = "generated root PARTUUID already in use";
                error = INSTALL_UNSAFE;
                break;
            }
        }
    }
    free(list);
    return error;
}

static install_error_t reserve(run_t *run, int fd, const device_t *before, bool fresh) {
    if (ioctl(fd, SZPONT_BLK_RESERVE, NULL) != 0) return INSTALL_RESERVATION;
    begin(run, STAGE_REVALIDATE);
    if (fresh) return revalidate_inventory(&run->result, before, NULL);
    device_t current = {0};
    load_device(&current, before->name, &(inventory_read_t){0});
    return revalidate_disk(&run->result, before, &current);
}

static install_error_t write_reserved(run_t *run, int fd, const char *name, prepared_t *prepared,
                                      full_prepared_t *full, bool deploy, bool boot) {
    install_result_t *r = &run->result;
    begin(run, STAGE_GPT);
    /* Validation failures before the first backup-table command are safe.
     * Even a failed first write can have transferred some sectors. */
    r->cause.gpt = install_gpt_write_disk(fd, r->plan, prepared->metadata, INSTALL_GPT_MAX);
    if (r->cause.gpt == GPT_IO_OK || (r->cause.gpt >= GPT_IO_BACKUP_TABLE && r->cause.gpt <= GPT_IO_BACKUP_MISMATCH))
        r->state = DISK_INCOMPLETE;
    if (r->cause.gpt != GPT_IO_OK) return INSTALL_GPT_IO;
    if (!full->esp) return INSTALL_OK;

    begin(run, STAGE_FAT32);
    r->cause.fat32 = install_fat32_write_prepared_disk(fd, full->esp);
    if (r->cause.fat32 != FAT32_OK) return INSTALL_FAT32_ERROR;
    begin(run, STAGE_EXT2);
    r->cause.ext2 = install_ext2_write_prepared_disk(fd, full->root);
    if (r->cause.ext2 != EXT2_OK) return INSTALL_EXT2_ERROR;
    if (boot) {
        begin(run, STAGE_ESP);
        r->cause.esp = install_esp_populate_disk(fd, full->esp, full->files, INSTALL_BOOT_FILES + 1);
        if (r->cause.esp != ESP_OK) return INSTALL_ESP_ERROR;
    }
    begin(run, STAGE_PUBLISH);
    r->publication = rescan_reserved(fd, name, r->plan, prepared->metadata, deploy);
    return deploy && r->publication != PUBLICATION_READY ? INSTALL_PUBLICATION : INSTALL_OK;
}

static bool inspecting(install_mode_t mode) {
    return mode == INSTALL_INSPECT || mode == INSTALL_VERIFY || mode == INSTALL_VERIFY_ESP;
}

static install_error_t inspect_layout(run_t *run, const device_t *disk, const device_t *list,
                                      int count, bool mount_root) {
    install_result_t *r = &run->result;
    r->detail = check_disk(disk, true);
    if (r->detail) return INSTALL_UNSAFE;
    r->table = disk->table;
    if (mount_root) {
        begin(run, STAGE_TARGET);
        if (install_target_check()) return INSTALL_TARGET;
    }
    const device_t *root = NULL;
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (p->disk != disk) continue;
        if (strcmp(p->mounted, "0") || strcmp(p->mode, disk->mode) || !p->start || !p->size ||
            !p->sector || !p->partition || !strcmp(disk->table, "unrecognized")) {
            r->detail = "mounted partition or inconsistent partition metadata";
            return INSTALL_UNSAFE;
        }
        if (p->partition == 2) root = p;
    }
    if (!strcmp(disk->table, "unrecognized")) {
        r->inspection = INSPECT_UNRECOGNIZED;
        return INSTALL_OK;
    }
    if (strcmp(disk->table, "gpt") || install_layout(disk->sector, disk->size / (disk->sector / 512), &r->plan) ||
        !published_layout(list, count, disk->name, r->plan, NULL)) {
        r->inspection = INSPECT_OTHER_LAYOUT;
        return INSTALL_OK;
    }
    begin(run, STAGE_RESOLVE);
    if (!root || !canonical_partuuid(root->partuuid)) {
        r->detail = "invalid root PARTUUID";
        return INSTALL_ROOT;
    }
    r->detail = select_root(r, list, count, root);
    return r->detail ? INSTALL_ROOT : INSTALL_OK;
}

static install_error_t verify_esp(run_t *run, const char *disk, install_boot_t **boot) {
    install_result_t *r = &run->result;
    if (r->inspection != INSPECT_UNKNOWN) {
        r->detail = "no matching SzpontOS GPT layout";
        return INSTALL_UNSAFE;
    }
    begin(run, STAGE_BOOT_SOURCE);
    *boot = install_boot_load();
    if (!*boot) return INSTALL_BOOT_SOURCE;
    limine_config_t config;
    esp_file_t files[INSTALL_BOOT_FILES + 1];
    if (!boot_files(*boot, r->partuuid, &config, files)) {
        r->detail = "ESP: cannot generate Limine configuration";
        return INSTALL_METADATA;
    }
    begin(run, STAGE_VERIFY_ESP);
    int fd = open(disk, O_RDONLY);
    if (fd < 0) return INSTALL_OPEN;
    r->cause.esp = install_esp_verify(fd, r->plan, files, INSTALL_BOOT_FILES + 1, &r->esp_mismatch);
    if (close(fd) < 0 && r->cause.esp == ESP_OK) return INSTALL_CLOSE;
    return r->cause.esp == ESP_OK ? INSTALL_OK : INSTALL_ESP_ERROR;
}

static install_error_t inspect_root(run_t *run, install_target_t *target, install_manifest_t **manifest) {
    install_result_t *r = &run->result;
    if (r->inspection != INSPECT_UNKNOWN) return INSTALL_OK;
    if (manifest) {
        begin(run, STAGE_SOURCE);
        *manifest = install_manifest_load();
        if (!*manifest) return INSTALL_SOURCE;
    }
    begin(run, STAGE_MOUNTPOINT);
    if (install_target_create(target)) return INSTALL_TARGET;
    begin(run, STAGE_INSPECT);
    install_inspect_root(r, target, manifest ? *manifest : NULL, deployment_progress, run);
    if (*target == TARGET_MOUNTED) return INSTALL_CLEANUP;
    if (r->inspection == INSPECT_UNKNOWN) {
        r->detail = "cannot safely read Ext2 installation metadata";
        return INSTALL_ROOT;
    }
    return INSTALL_OK;
}

static install_error_t execute(run_t *run, install_mode_t mode, const char *disk,
                               const device_t *list, int count, install_target_t *target,
                               install_manifest_t **manifest, install_boot_t **boot) {
    install_result_t *r = &run->result;
    bool deploy = mode == INSTALL_DEPLOY || mode == INSTALL_UEFI;
    bool preflight = mode == INSTALL_PREFLIGHT;
    const device_t *d = NULL;
    if (mode != INSTALL_VERIFY_SOURCE) {
        for (int i = 0; i < count; i++)
            if (!strcmp(list[i].name, disk + 5)) d = &list[i];
        if (!d) return INSTALL_NOT_FOUND;
        if (inspecting(mode)) {
            install_error_t error = inspect_layout(run, d, list, count, mode != INSTALL_VERIFY_ESP);
            if (error) return error;
            if (mode == INSTALL_VERIFY_ESP) return verify_esp(run, disk, boot);
            error = inspect_root(run, target, mode == INSTALL_VERIFY ? manifest : NULL);
            if (!error && mode == INSTALL_VERIFY &&
                (r->inspection != INSPECT_COMMITTED || r->files != FILES_MATCH))
                return INSTALL_VERIFICATION;
            return error;
        }
        r->detail = plan_layout(d, &r->plan);
        if (r->detail) return INSTALL_UNSAFE;
        r->table = d->table;
        if (deploy || preflight) {
            begin(run, STAGE_TARGET);
            if (has_partition_nodes(list, count, d)) return INSTALL_EXISTING_NODES;
            if (install_target_check()) return INSTALL_TARGET;
        }
    }
    if (deploy || preflight || mode == INSTALL_VERIFY_SOURCE) {
        begin(run, STAGE_SOURCE);
        *manifest = install_manifest_load();
        if (!*manifest) return INSTALL_SOURCE;
        if (mode != INSTALL_DEPLOY) {
            begin(run, STAGE_BOOT_SOURCE);
            *boot = install_boot_load();
            if (!*boot) return INSTALL_BOOT_SOURCE;
        }
        if (mode == INSTALL_VERIFY_SOURCE) return INSTALL_OK;
    }
    if (deploy) {
        begin(run, STAGE_MOUNTPOINT);
        if (install_target_create(target)) return INSTALL_TARGET;
    }

    int fd = -1;
    install_error_t error = INSTALL_OK;
    if (!preflight && mode != INSTALL_PLAN) {
        begin(run, STAGE_RESERVE);
        fd = open(disk, O_RDWR);
        if (fd < 0) return INSTALL_OPEN;
        error = reserve(run, fd, d, deploy);
    }
    prepared_t prepared = {0};
    full_prepared_t full = {0};
    if (!error) {
        if (mode != INSTALL_PLAN) begin(run, STAGE_PREFLIGHT);
        error = prepare_in_memory(r, &prepared, mode != INSTALL_WRITE_GPT && mode != INSTALL_PLAN,
                                  *manifest, *boot, &full);
    }
    if (!error && (deploy || preflight)) error = revalidate_inventory(r, d, &prepared);
    if (!error && fd >= 0) error = write_reserved(run, fd, d->name, &prepared, &full, deploy, *boot != NULL);
    release_full(&full);
    if (fd >= 0) {
        if (!error) begin(run, STAGE_CLOSE);
        if (close(fd) < 0 && !error) return INSTALL_CLOSE;
    }
    if (error || !deploy) return error;

    begin(run, STAGE_RESOLVE);
    r->detail = resolve_root(r, d->name, &prepared);
    if (r->detail) return INSTALL_ROOT;
    return install_deploy(*manifest, r->root_path, &prepared.root, mode == INSTALL_UEFI,
                          target, deployment_progress, run) ? INSTALL_DEPLOYMENT : INSTALL_OK;
}

install_result_t install_run(const install_request_t *request, install_progress_t progress, void *context) {
    run_t run = {.progress = progress, .context = context};
    install_result_t *r = &run.result;
    begin(&run, STAGE_REQUEST);
    r->error = INSTALL_INVALID_REQUEST;
    if (!request) return *r;
    install_mode_t mode = request->mode;
    if (mode < INSTALL_VERIFY_SOURCE || mode > INSTALL_UEFI) return *r;
    const char *path = request->disk;
    char disk[sizeof("/dev/") + sizeof(((device_t *)0)->name)];
    if (mode == INSTALL_VERIFY_SOURCE) {
        if (path) return *r;
    } else {
        if (!path || strncmp(path, "/dev/", 5) || !install_valid_name(path + 5)) return *r;
        strcpy(disk, path);
    }
    if (mode >= INSTALL_WRITE_GPT) {
        if (!request->confirm_erase || strcmp(disk, request->confirm_erase)) return *r;
        if (geteuid() != 0) {
            r->error = INSTALL_PERMISSION;
            return *r;
        }
    } else if (request->confirm_erase) return *r;

    r->error = INSTALL_OK;
    device_t *list = NULL;
    int count = 0;
    if (mode != INSTALL_VERIFY_SOURCE) {
        begin(&run, STAGE_PLAN);
        bool strict = inspecting(mode) || mode == INSTALL_PREFLIGHT || mode == INSTALL_DEPLOY || mode == INSTALL_UEFI;
        count = enumerate(&list, request->inventory_warning, strict ? INVENTORY_STRICT : INVENTORY_RELAXED, &r->detail);
        if (count == INCOMPLETE_IDENTITY) {
            r->error = INSTALL_UNSAFE;
            return *r;
        }
        if (count < 0) {
            r->error = INSTALL_ENUMERATION;
            return *r;
        }
    }
    install_manifest_t *manifest = NULL;
    install_boot_t *boot = NULL;
    install_target_t target = TARGET_UNOWNED;
    r->error = execute(&run, mode, disk, list, count, &target, &manifest, &boot);
    install_stage_t last = r->stage;
    begin(&run, STAGE_CLEANUP);
    int cleanup = install_target_release(&target);
    install_boot_release(boot);
    free(manifest);
    free(list);
    if (inspecting(mode) && (cleanup || r->error == INSTALL_CLEANUP)) {
        r->inspection = INSPECT_UNKNOWN;
        r->fstab = FSTAB_UNCHECKED;
        r->files = FILES_UNCHECKED;
        r->error = INSTALL_CLEANUP;
    } else if (cleanup && !r->error) r->error = INSTALL_CLEANUP;
    else r->stage = last;
    if (!r->error) {
        if (mode == INSTALL_WRITE_GPT) r->state = DISK_GPT_VERIFIED;
        if (mode == INSTALL_PREPARE) r->state = DISK_PREPARED;
        if (mode == INSTALL_DEPLOY) r->state = DISK_DEPLOYED;
        if (mode == INSTALL_UEFI) r->state = DISK_INSTALL_VERIFIED;
    }
    return *r;
}

