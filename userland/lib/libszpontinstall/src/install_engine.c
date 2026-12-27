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
#include <SzpontInstall/install_engine.h>
#include <SzpontInstall/install_inventory.h>
#include <SzpontInstall/install_commit.h>
#include <SzpontInstall/install_boot.h>
#include <SzpontInstall/install_gpt_disk.h>
#include "install_repair.h"
#include "install_reinstall.h"
#include "install_recovery.h"
#include "install_fresh.h"
#include <SzpontInstall/block_identity.h>

typedef struct {
    uint8_t metadata[INSTALL_GPT_MAX];
    uint64_t published_generation, published_write;
    install_root_t root;
} prepared_t;

bool install_valid_name(const char *name) {
    return block_valid_name(name);
}

static int visible(const struct dirent *entry) {
    return strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..");
}

#define MAX_BLOCKS (UINT64_MAX / 512)

static void load_device(device_t *d, const char *name, inventory_read_t *inventory) {
    strcpy(d->name, name);
    partition_attrs_t p;
    d->is_partition = partition_attrs(name, inventory, &p);
    attribute_t ro = attribute(name, "ro", inventory), mounted = attribute(name, "mounted", inventory);
    d->mode = !strcmp(ro.text, "1") ? "ro" : !strcmp(ro.text, "0") ? "rw" : "access unknown";
    d->mounted = !strcmp(mounted.text, "1") ? "1" : !strcmp(mounted.text, "0") ? "0" : "unknown";
    d->size = decimal(attribute(name, "size", inventory).text, MAX_BLOCKS);
    d->sector = decimal(attribute(name, "queue/logical_block_size", inventory).text, 4096);
    if (d->sector < 512 || (d->sector & (d->sector - 1))) d->sector = 0;
    if (d->is_partition) {
        if (install_valid_name(p.parent.text)) strcpy(d->parent, p.parent.text);
        d->start = decimal(p.start.text, MAX_BLOCKS);
        /* GPT_TABLE_LIMIT / minimum entry stride; sparse indices are legal. */
        d->partition = decimal(p.number.text, 1024 * 1024 / 128);
        if (strlen(p.uuid.text) < sizeof(d->partuuid)) strcpy(d->partuuid, p.uuid.text);
    } else {
        attribute_t generation = attribute(name, "partition_generation", inventory);
        d->generation = decimal(generation.text, UINT64_MAX);
        d->write_generation = decimal(attribute(name, "write_generation", inventory).text, UINT64_MAX);
        if (generation.state != ABSENT && !d->generation) inventory->failed = true;
        attribute_t model = attribute(name, "model", inventory);
        if (strlen(model.text) < sizeof(d->model) && strspn(model.text, " ") < strlen(model.text))
            strcpy(d->model, model.text);
        d->table = table_status(attribute(name, "partition_table", inventory).text)->name;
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

/* Only validated names reach the inventory. Keep the path after free(list). */
static void inventory_error(install_result_t *r, const device_t *device, const char *reason) {
    if (!r) return;
    r->detail = reason;
    snprintf(r->inventory_path, sizeof(r->inventory_path), "/dev/%s", device->name);
}

/* An unknown, stale or partial scan can hide a duplicate root PARTUUID even when
 * every published child has a valid ID. Check disks before their children. */
static bool complete_identities(const device_t *list, int count, inventory_mode_t mode, install_result_t *r) {
    bool final = mode == INVENTORY_BEFORE_GPT;
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (p->is_partition) continue;
        const table_status_t *status = table_status(p->table);
        const char *reason = final ? status->before_gpt_error : status->identity_error;
        if (!reason) continue;
        inventory_error(r, p, reason);
        return false;
    }
    /* Only a known MBR parent permits a missing disk signature. */
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (p->is_partition && (!p->disk || (!p->partuuid[0] && strcmp(p->disk->table, "mbr")))) {
            inventory_error(r, p, final ? "cannot establish partition identity before GPT write"
                                        : "cannot establish partition identity");
            return false;
        }
    }
    return true;
}

enum { INCOMPLETE_IDENTITY = -2 };

static int enumerate(device_t **devices, void (*warning)(const char *), inventory_mode_t mode, install_result_t *r) {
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
    if (strict && !complete_identities(list, valid, mode, r)) {
        free(list);
        return INCOMPLETE_IDENTITY;
    }
    *devices = list;
    return count && !list ? -1 : valid;
}

int install_enumerate(device_t **devices, void (*warning)(const char *)) {
    return enumerate(devices, warning, INVENTORY_RELAXED, NULL);
}

static const char *check_disk(const device_t *d, bool inspect, install_refusal_t *refusal) {
    if (d->is_partition) return "partition or partition markers present; select a whole disk";
    const table_status_t *status = table_status(d->table);
    if (!strcmp(d->table, "stale")) return status->disk_error;
    if (strcmp(d->mounted, "0")) {
        bool mounted = !strcmp(d->mounted, "1");
        if (refusal) *refusal = mounted ? REFUSAL_MOUNTED : REFUSAL_MOUNT_UNKNOWN;
        return mounted ? "disk or child partition is mounted" : "unknown mount state";
    }
    if (!strcmp(d->mode, "ro")) {
        if (!inspect) return "read-only disk";
    } else if (strcmp(d->mode, "rw")) return "unknown access mode";
    if (status->disk_error) return status->disk_error;
    if (!d->sector) return "unknown or invalid logical sector size";
    if (!d->size) return "unknown disk size or inconsistent geometry";

    return NULL;
}

static const char *plan_layout(const device_t *d, layout_options_t options, layout_t *plan, install_refusal_t *refusal) {
    const char *error = check_disk(d, false, refusal);
    return error ? error : install_plan_layout(d->sector, d->size / (d->sector / 512), options, plan);
}

typedef struct {
    char text[1024];
    size_t len;
} limine_config_t;

typedef struct {
    fat32_context_t *esp;
    uint32_t esp_serial;
    ext2_context_t *root, *home;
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
                     "timeout: 3\nserial: yes\n\n/SzpontOS\n%s"
                     "    cmdline: root=PARTUUID=%s rootfstype=ext2 rw " INSTALL_COMMIT_OPTION "\n"
                     "\n/SzpontOS rescue\n%s    cmdline: rescue root=PARTUUID=%s rootfstype=ext2 rw " INSTALL_COMMIT_OPTION "\n"
                     "\n/SzpontOS text login\n%s    cmdline: root=PARTUUID=%s rootfstype=ext2 rw " INSTALL_COMMIT_OPTION " " INSTALL_TEXT_OPTION "\n",
                     entry, partuuid, entry, partuuid, entry, partuuid);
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
    install_ext2_release(full->home);
    install_ext2_release(full->root);
    install_fat32_release(full->esp);
}

/* Plan and construct every filesystem object in memory. This is shared by
 * preflight and the reserved write path; it performs no target I/O. */
static install_error_t prepare_in_memory(install_result_t *r, prepared_t *prepared, bool filesystems,
                                         const install_manifest_t *manifest, const install_boot_t *boot,
                                         full_prepared_t *full) {
    r->plan.options.bios = boot && r->plan.sector == 512;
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
    full->esp_serial = serial;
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
    if (plan.home_end) {
        if (!partition_guid(prepared->root.home_partuuid, plan, prepared->metadata, 2)) {
            r->detail = "invalid home PARTUUID";
            return INSTALL_METADATA;
        }
        r->cause.ext2 = install_ext2_prepare_home(plan, &full->home);
        if (r->cause.ext2 != EXT2_OK) return INSTALL_EXT2_ERROR;
        install_ext2_uuid(full->home, prepared->root.home_uuid);
        if (!memcmp(prepared->root.ext2_uuid, prepared->root.home_uuid, 16)) {
            r->detail = "duplicate Ext2 UUID";
            return INSTALL_METADATA;
        }
    }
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
    const uint64_t bounds[] = {plan.esp_start, plan.root_start, plan.root_end, plan.home_end};
    bool seen[3] = {false};
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (!p->disk || strcmp(p->disk->name, name)) continue;
        if (strcmp(p->disk->table, "gpt") || p->disk->size != plan.total * scale ||
            p->disk->sector != plan.sector || p->sector != plan.sector ||
            (metadata && strcmp(p->mode, "rw")) || p->partition < 1 || p->partition > (plan.home_end ? 3u : 2u)) return false;
        unsigned index = p->partition - 1;
        if (seen[index] || p->start != bounds[index] * scale ||
            p->size != (bounds[index + 1] - bounds[index]) * scale) return false;

        char uuid[37];
        if (metadata && (!partition_guid(uuid, plan, metadata, index) || strcmp(uuid, p->partuuid))) return false;
        seen[index] = true;
    }
    return seen[0] && seen[1] && (!plan.home_end || seen[2]);
}

/* A publication failure does not undo verified on-disk preparation. */
static install_publication_t rescan_reserved(int fd, const char *name, layout_t plan, prepared_t *prepared,
                                             bool deploy) {
    if (ioctl(fd, SZPONT_BLK_RESCAN_RESERVED, NULL) != 0)
        return errno == EEXIST ? PUBLICATION_EXISTING : PUBLICATION_FAILED;
    device_t *list;
    int count = enumerate(&list, NULL, deploy ? INVENTORY_STRICT : INVENTORY_RELAXED, NULL);
    if (count < 0) return PUBLICATION_UNREADABLE;
    bool matches = published_layout(list, count, name, plan, prepared->metadata);
    for (int i = 0; matches && i < count; ++i)
        if (!list[i].is_partition && !strcmp(list[i].name, name)) {
            prepared->published_generation = list[i].generation;
            prepared->published_write = list[i].write_generation;
        }
    free(list);
    return matches ? PUBLICATION_READY : PUBLICATION_MISMATCH;
}

static const char *select_root(install_result_t *r, const device_t *list, int count, const device_t *root) {
    snprintf(r->root_path, sizeof(r->root_path), "/dev/%s", root->name);
    strcpy(r->partuuid, root->partuuid);
    const char *conflict = NULL;
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (p == root || strcasecmp(p->partuuid, root->partuuid)) continue;
        if (conflict) r->root_extra_matches++;
        if (!conflict || strcmp(p->name, conflict) < 0) conflict = p->name;
    }
    if (!conflict) return NULL;
    snprintf(r->root_conflict_path, sizeof(r->root_conflict_path), "/dev/%s", conflict);
    return "ambiguous root PARTUUID";
}

static const char *select_home(install_result_t *r, const device_t *list, int count, const device_t *home) {
    if (!home || !canonical_partuuid(home->partuuid)) return "invalid home PARTUUID";
    for (int i = 0; i < count; ++i)
        if (&list[i] != home && !strcasecmp(list[i].partuuid, home->partuuid)) return "ambiguous home PARTUUID";
    snprintf(r->home_path, sizeof(r->home_path), "/dev/%s", home->name);
    strcpy(r->home_partuuid, home->partuuid);
    return NULL;
}

static const char *resolve_root(install_result_t *r, const char *name, const prepared_t *prepared) {
    device_t *list;
    int count = enumerate(&list, NULL, INVENTORY_STRICT, r);
    if (count == INCOMPLETE_IDENTITY) return r->detail;
    if (count < 0) return "cannot rediscover deployment target";
    const char *error = "stale, mounted or mismatched deployment target";
    const device_t *root = NULL, *home = NULL;
    if (!published_layout(list, count, name, r->plan, prepared->metadata)) goto done;
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (!p->disk || strcmp(p->disk->name, name)) continue;
        if (p->disk->generation != prepared->published_generation ||
            p->disk->write_generation != prepared->published_write || strcmp(p->mounted, "0") ||
            strcmp(p->disk->mounted, "0") || strcmp(p->disk->mode, "rw")) goto done;
        if (p->partition == 2) root = p;
        if (p->partition == 3) home = p;
    }
    if (root) error = select_root(r, list, count, root);
    if (!error && r->plan.home_end) error = select_home(r, list, count, home);
done:
    free(list);
    return error;
}

static bool fresh_identity(struct szpont_blk_fresh *out, layout_t p, const prepared_t *prepared) {
    struct szpont_blk_fresh pin = {.map = {
        .sector_size = p.sector, .sector_count = p.total,
        .esp = {.start_lba = p.esp_start, .end_lba = p.root_start},
        .root = {.start_lba = p.root_start, .end_lba = p.root_end}
    }};
    memcpy(pin.map.disk_guid, prepared->metadata + p.sector + 56, 16);
    memcpy(&pin.map.entries_crc, prepared->metadata + p.sector + 88, sizeof(pin.map.entries_crc));
    if (!partition_guid(pin.map.esp.partuuid, p, prepared->metadata, 0)) return false;
    strcpy(pin.map.root.partuuid, prepared->root.partuuid);
    memcpy(pin.root_uuid, prepared->root.ext2_uuid, 16);
    if (p.home_end) {
        pin.map.home.start_lba = p.root_end;
        pin.map.home.end_lba = p.home_end;
        strcpy(pin.map.home.partuuid, prepared->root.home_partuuid);
        memcpy(pin.home_uuid, prepared->root.home_uuid, 16);
    }
    *out = pin;
    return true;
}

typedef struct {
    install_result_t result;
    const device_t *inventory;
    int count;
    install_profile_t profile;
    install_config_t config;
    layout_options_t layout;
    bool replace_partitions;
    const install_binding_t *expected_binding;
    const install_reinstall_target_t *expected_reinstall;
    bool recovering;
    const install_recovery_t *expected_recovery;
    install_operation_t operation;
    reinstall_snapshot_t *snapshot;
    int reservation;
    uint64_t verified_generation;
    install_progress_t progress;
    void *context;
} run_t;

static bool inventory_matches(const run_t *run, const device_t *list, int count) {
    if (!run->inventory) return true;
    if (count != run->count) return false;
    for (int i = 0; i < count; i++) {
        const device_t *a = &run->inventory[i], *b = &list[i];
        if ((run->result.repairing || run->result.reinstalling) && !strcmp(a->name, run->result.checked_disk + 5) &&
            (run->verified_generation ? run->verified_generation : a->write_generation) != b->write_generation) return false;
        if (strcmp(a->name, b->name) || strcmp(a->parent, b->parent) ||
            strcmp(a->model, b->model) || strcmp(a->partuuid, b->partuuid) ||
            strcmp(a->mode, b->mode) || strcmp(a->mounted, b->mounted) ||
            a->is_partition != b->is_partition || a->size != b->size ||
            a->generation != b->generation || a->start != b->start || a->sector != b->sector || a->partition != b->partition ||
            (!a->is_partition && strcmp(a->table, b->table))) return false;
    }
    return true;
}

static void begin(void *context, install_stage_t stage) {
    run_t *run = context;
    run->result.stage = stage;
    if (run->progress) run->progress(run->context, &run->result, 0, 0, 0);
}

static void deployment_progress(void *context, enum deploy_phase phase, uint64_t bytes,
                                unsigned completed, unsigned total) {
    run_t *run = context;
    static const install_stage_t stages[] = {
        [COPY_SYSTEM] = STAGE_COPY, [VERIFY_SYSTEM] = STAGE_VERIFY,
        [WRITE_COMMIT] = STAGE_COMMIT, [VERIFY_COMMIT] = STAGE_VERIFY_COMMIT,
        [SYNC_SYSTEM] = STAGE_SYNC_SYSTEM, [SYNC_COMMIT] = STAGE_SYNC_COMMIT
    };
    run->result.stage = stages[phase];
    if (run->progress) run->progress(run->context, &run->result, bytes, completed, total);
}

static install_error_t revalidate_disk(install_result_t *r, const device_t *before, const device_t *current) {
    if (!current || current->is_partition) return INSTALL_CHANGED;
    layout_t plan;
    r->detail = plan_layout(current, r->plan.options, &plan, NULL);
    if (r->detail) return INSTALL_UNSAFE;
    if (current->generation != before->generation || current->size != before->size || current->sector != before->sector ||
        strcmp(current->table, before->table) || strcmp(current->model, before->model))
        return INSTALL_CHANGED;
    return INSTALL_OK;
}

/* Reservation protects the target, but other disks can publish partitions
 * while metadata is being prepared. Check the generated ID on the final pass. */
static install_error_t revalidate_inventory(run_t *run, const device_t *before,
                                            const prepared_t *prepared) {
    install_result_t *r = &run->result;
    device_t *list;
    int count = enumerate(&list, NULL, prepared ? INVENTORY_BEFORE_GPT : INVENTORY_STRICT, r);
    if (count == INCOMPLETE_IDENTITY) return INSTALL_UNSAFE;
    if (count < 0) {
        if (!prepared) return INSTALL_ENUMERATION;
        r->detail = "cannot enumerate block devices before GPT write";
        return INSTALL_UNSAFE;
    }
    const device_t *current = NULL;
    for (int i = 0; i < count; i++)
        if (!strcmp(list[i].name, before->name)) current = &list[i];
    install_error_t error = !run->replace_partitions && has_partition_nodes(list, count, before)
        ? INSTALL_EXISTING_NODES : revalidate_disk(r, before, current);
    if (!inventory_matches(run, list, count)) error = INSTALL_CHANGED;
    if (!error && prepared) {
        for (unsigned j = 0; !error && j < (r->plan.home_end ? 3u : 2u); ++j) {
            char uuid[37];
            if (!partition_guid(uuid, r->plan, prepared->metadata, j)) { error = INSTALL_METADATA; break; }
            for (int i = 0; i < count; i++) {
                if (!list[i].is_partition || strcasecmp(list[i].partuuid, uuid)) continue;
                inventory_error(r, &list[i], j == 1 ? "generated root PARTUUID already in use" : "generated PARTUUID already in use");
                error = INSTALL_UNSAFE;
                break;
            }
        }
    }
    free(list);
    return error;
}

static install_error_t reserve(run_t *run, int fd, const device_t *before, bool check_inventory) {
    unsigned long command = run->replace_partitions ? SZPONT_BLK_RESERVE_REPLACE : SZPONT_BLK_RESERVE;
    struct szpont_blk_layout layout = {.generation = before->generation, .replace = run->replace_partitions,
                                       .partitions = run->result.plan.home_end ? 3 : 2};
    if (check_inventory && !before->generation) return INSTALL_CHANGED;
    bool pin = check_inventory;
    if (ioctl(fd, pin ? SZPONT_BLK_RESERVE_LAYOUT : command, pin ? &layout : NULL) != 0) {
        if (pin && (errno == EAGAIN || errno == EEXIST)) return INSTALL_CHANGED;
        if (run->replace_partitions) run->result.detail = errno == ENOSPC
            ? "No free partition slots. Reboot into the live ISO."
            : "Cannot reserve disk for partition replacement.";
        return INSTALL_RESERVATION;
    }
    begin(run, STAGE_REVALIDATE);
    if (check_inventory) return revalidate_inventory(run, before, NULL);
    device_t current = {0};
    load_device(&current, before->name, &(inventory_read_t){0});
    return revalidate_disk(&run->result, before, &current);
}

static install_error_t write_reserved(run_t *run, int fd, const char *name, prepared_t *prepared,
                                      full_prepared_t *full, bool deploy, fresh_record_t *fresh) {
    install_result_t *r = &run->result;
    begin(run, STAGE_GPT);
    /* Validation failures before the first backup-table command are safe.
     * Even a failed first write can have transferred some sectors. */
    r->cause.gpt = install_gpt_write_disk(fd, r->plan, prepared->metadata, INSTALL_GPT_MAX);
    if (r->cause.gpt == GPT_IO_OK || (r->cause.gpt >= GPT_IO_BACKUP_TABLE && r->cause.gpt <= GPT_IO_BACKUP_MISMATCH))
        r->state = DISK_INCOMPLETE;
    if (r->cause.gpt != GPT_IO_OK) return INSTALL_GPT_IO;
    if (!full->esp) return INSTALL_OK;
    if (fresh && !install_fresh_publish(fd, fresh, SZPONT_FRESH_PREPARING)) return INSTALL_METADATA;

    begin(run, STAGE_FAT32);
    r->cause.fat32 = install_fat32_write_prepared_disk(fd, full->esp);
    if (r->cause.fat32 != FAT32_OK) return INSTALL_FAT32_ERROR;
    begin(run, STAGE_EXT2);
    r->cause.ext2 = install_ext2_write_prepared_disk(fd, full->root);
    if (r->cause.ext2 != EXT2_OK) return INSTALL_EXT2_ERROR;
    if (full->home) {
        r->cause.ext2 = install_ext2_write_prepared_disk(fd, full->home);
        if (r->cause.ext2 != EXT2_OK) return INSTALL_EXT2_ERROR;
    }
    if (fresh) {
        begin(run, STAGE_ESP);
        r->cause.esp = install_esp_populate_disk(fd, full->esp, full->files, INSTALL_BOOT_FILES + 1);
        if (r->cause.esp != ESP_OK) return INSTALL_ESP_ERROR;
        if (!install_fresh_publish(fd, fresh, SZPONT_FRESH_COPYING)) return INSTALL_METADATA;
    }
    begin(run, STAGE_PUBLISH);
    r->publication = rescan_reserved(fd, name, r->plan, prepared, deploy);
    return deploy && r->publication != PUBLICATION_READY ? INSTALL_PUBLICATION : INSTALL_OK;
}

static bool inspecting(install_mode_t mode) {
    return mode == INSTALL_INSPECT || mode == INSTALL_VERIFY || mode == INSTALL_VERIFY_ESP ||
           mode == INSTALL_VERIFY_ALL || mode == INSTALL_REPAIR_CHECK || mode == INSTALL_REPAIR_BOOT ||
           mode == INSTALL_REINSTALL_CHECK || mode == INSTALL_REINSTALL_KEEP_HOME ||
           mode == INSTALL_RECOVER_CHECK || mode == INSTALL_RECOVER_APPLY;
}

static install_error_t inspect_layout(run_t *run, const device_t *disk, const device_t *list,
                                      int count, bool mount_root) {
    install_result_t *r = &run->result;
    r->detail = check_disk(disk, true, NULL);
    if (r->detail) return INSTALL_UNSAFE;
    r->table = disk->table;
    if (mount_root) {
        begin(run, STAGE_TARGET);
        if (install_target_check()) return INSTALL_TARGET;
    }
    const device_t *root = NULL, *home = NULL;
    for (int i = 0; i < count; i++) {
        const device_t *p = &list[i];
        if (p->disk != disk) continue;
        if (strcmp(p->mounted, "0") || strcmp(p->mode, disk->mode) || !p->start || !p->size ||
            !p->sector || !p->partition || !strcmp(disk->table, "unrecognized")) {
            r->detail = "mounted partition or inconsistent partition metadata";
            return INSTALL_UNSAFE;
        }
        if (p->partition == 2) root = p;
        if (p->partition == 3) home = p;
    }
    if (!strcmp(disk->table, "unrecognized")) {
        r->inspection = INSPECT_UNRECOGNIZED;
        return INSTALL_OK;
    }
    layout_options_t detected = {.root_mib = root ? root->size / 2048 : 0, .separate_home = home != NULL};
    if (strcmp(disk->table, "gpt") || !detected.root_mib ||
        install_plan_layout(disk->sector, disk->size / (disk->sector / 512), detected, &r->plan) ||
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
    if (!r->detail && home) r->detail = select_home(r, list, count, home);
    return r->detail ? INSTALL_ROOT : INSTALL_OK;
}

static install_error_t check_boot_files(run_t *run, const char *disk, install_boot_t **boot) {
    install_result_t *r = &run->result;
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
    uint8_t metadata[INSTALL_GPT_MAX];
    r->detail = install_read_gpt(fd, r->plan, metadata);
    if (r->detail) {
        close(fd);
        return INSTALL_METADATA;
    }
    r->plan.options.bios = metadata[0] != 0;
    r->esp.cause = install_esp_verify(fd, r->plan, files, INSTALL_BOOT_FILES + 1, &r->esp.mismatch);
    if (close(fd) < 0 && r->esp.cause == ESP_OK) {
        r->stage = STAGE_CLOSE;
        return INSTALL_CLOSE;
    }
    return r->esp.cause == ESP_OK ? INSTALL_OK : INSTALL_ESP_ERROR;
}

static install_error_t verify_esp(run_t *run, const char *disk, install_boot_t **boot) {
    install_result_t *r = &run->result;
    install_error_t error = check_boot_files(run, disk, boot);
    r->esp.check = (install_check_result_t){
        .status = !error ? CHECK_MATCH : r->esp.cause == ESP_MISMATCH ? CHECK_MISMATCH : CHECK_ERROR,
        .error = error, .stage = r->stage, .detail = r->detail
    };
    r->cause.esp = r->esp.cause;
    r->esp_mismatch = r->esp.mismatch;
    return error;
}

static install_error_t read_root(run_t *run, install_target_t *target, install_manifest_t **manifest) {
    install_result_t *r = &run->result;
    if (manifest) {
        begin(run, STAGE_SOURCE);
        *manifest = install_manifest_load(run->profile);
        if (!*manifest) return INSTALL_SOURCE;
    }
    begin(run, STAGE_MOUNTPOINT);
    if (install_target_create(target)) return INSTALL_TARGET;
    begin(run, STAGE_INSPECT);
    install_inspect_root(r, target, run->snapshot, run->snapshot ? run->reservation : -1,
                         manifest ? *manifest : NULL, deployment_progress, run);
    if (*target != TARGET_PRIVATE) return INSTALL_CLEANUP;
    if (r->inspection == INSPECT_UNKNOWN) {
        r->detail = "cannot safely read Ext2 installation metadata";
        return INSTALL_ROOT;
    }
    return INSTALL_OK;
}

static install_error_t inspect_root(run_t *run, install_target_t *target, install_manifest_t **manifest) {
    install_result_t *r = &run->result;
    install_error_t error = read_root(run, target, manifest);
    bool match = r->inspection == INSPECT_COMMITTED && (!manifest || r->files == FILES_MATCH);
    r->root.inspection = r->inspection;
    r->root.fstab = r->fstab;
    r->root.files = r->files;
    r->root.check = (install_check_result_t){
        .status = error || r->files == FILES_IO ? CHECK_ERROR : match ? CHECK_MATCH : CHECK_MISMATCH,
        .stage = r->files != FILES_IO && (r->inspection == INSPECT_NO_COMMIT ||
                 r->inspection == INSPECT_INVALID_COMMIT) ? STAGE_INSPECT : r->stage,
        .error = error || match ? error : INSTALL_VERIFICATION, .detail = r->detail
    };
    /* Preserve the CLI's combined file failure and metadata-only diagnosis. */
    if (r->files == FILES_IO) r->files = FILES_FAILED;
    return manifest ? r->root.check.error : error;
}

/* Cleanup invalidates root. Otherwise prefer operational failures over
 * mismatches, breaking ties in check order (ESP first). */
static void aggregate_checks(install_result_t *r) {
    const install_check_result_t *esp = &r->esp.check, *root = &r->root.check;
    const install_check_result_t *result = root;
    if (root->error != INSTALL_CLEANUP &&
        (esp->status == CHECK_ERROR || (esp->status == CHECK_MISMATCH && root->status != CHECK_ERROR)))
        result = esp;
    r->error = result->error;
    r->stage = result->stage;
    r->detail = result->detail;
}

/* The publication ID protects the map, while write_generation covers writes
 * through any alias between the read-only Ext2 mount and exclusive access. */
static install_error_t repair_revalidate(void *context) {
    run_t *run = context;
    device_t *now = NULL;
    int count = enumerate(&now, NULL, INVENTORY_STRICT, &run->result);
    if (count < 0) return INSTALL_ENUMERATION;
    bool same = inventory_matches(run, now, count);
    free(now);
    return same ? INSTALL_OK : INSTALL_CHANGED;
}

/* Our own writes advanced the counter. Pin it again before the final
 * read-only passes, then compare under exclusive reservation. */
static bool checkpoint(void *context) {
    run_t *run = context;
    inventory_read_t scan = {0};
    attribute_t attr = attribute(run->result.checked_disk + 5, "write_generation", &scan);
    run->verified_generation = decimal(attr.text, UINT64_MAX);
    return !scan.failed && run->verified_generation;
}

static install_error_t existing_system(run_t *run, const device_t *d, const device_t *list, int count,
                                       install_target_t *target, install_boot_t **boot, int reader,
                                       install_manifest_t **manifest) {
    install_result_t *r = &run->result;
    if (!d->generation || !d->write_generation || strcmp(d->mode, "rw")) {
        r->detail = "Expected a writable disk with known generations";
        return INSTALL_UNSAFE;
    }
    uint8_t metadata[INSTALL_GPT_MAX];
    r->detail = install_repair_read_gpt(reader, r->plan, metadata);
    if (r->detail) return INSTALL_UNSAFE;
    r->plan.options.bios = metadata[0] != 0;
    if (!published_layout(list, count, d->name, r->plan, metadata)) return INSTALL_CHANGED;
    const device_t *esp = NULL;
    for (int i = 0; i < count; ++i) {
        if (list[i].disk != d || list[i].partition != 1) continue;
        esp = &list[i];
        for (int j = 0; j < count; ++j) {
            if (i != j && !strcasecmp(esp->partuuid, list[j].partuuid)) {
                r->detail = "Ambiguous ESP PARTUUID";
                return INSTALL_UNSAFE;
            }
        }
    }
    if (!esp) return INSTALL_CHANGED;
    install_repair_t op = {.result = r, .disk = d, .esp = esp, .metadata = metadata,
                           .expected_recovery = run->expected_recovery,
                           .reader = reader, .reservation = -1, .context = run, .stage = begin, .revalidate = repair_revalidate,
                           .checkpoint = checkpoint};
    bool unformatted;
    install_error_t probe = install_recovery_probe(&op, &unformatted);
    if (probe) return probe;
    if (r->recovery.record == RECORD_FRESH) {
        if (!run->recovering) {
            r->detail = "Fresh installation transaction present; use --recover-check";
            return INSTALL_UNSAFE;
        }
        fresh_record_t fresh;
        install_error_t error = install_fresh_load(&op, &fresh, manifest, boot);
        if (error || r->recovery.state == RECOVERY_INCOMPLETE) return error;
        limine_config_t config;
        esp_file_t files[INSTALL_BOOT_FILES + 1];
        if (!boot_files(*boot, r->partuuid, &config, files)) return INSTALL_METADATA;
        op.files = files;
        run->reservation = open(r->checked_disk, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
        if (run->reservation < 0) return INSTALL_OPEN;
        op.reservation = run->reservation;
        return install_fresh_execute(&op, &fresh, *manifest, target, deployment_progress, true);
    }
    if (r->recovery.record != RECORD_EMPTY) {
        if (run->recovering) {
            r->reinstalling = true;
            r->repairing = false;
        } else if (!r->reinstalling) {
            r->detail = "Nonempty reinstall record; use --recover-check";
            return INSTALL_UNSAFE;
        }
    } else if (run->recovering && unformatted) {
        r->recovery.state = RECOVERY_INCOMPLETE;
        return run->expected_recovery ? INSTALL_CHANGED : repair_revalidate(run);
    }
    if (r->reinstalling && !*r->home_path) {
        r->detail = "Reinstallation requires a separate /home partition";
        return INSTALL_UNSAFE;
    }
    reinstall_snapshot_t snapshot = {0};
    if (r->reinstalling) {
        run->snapshot = &snapshot;
        begin(run, STAGE_RESERVE);
        run->reservation = open(r->checked_disk, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
        if (run->reservation < 0) return INSTALL_OPEN;
        op.reservation = run->reservation;
        install_error_t admission = install_reinstall_reserve(&op);
        if (admission) return admission;
    }
    install_error_t error = inspect_root(run, target, NULL);
    r->recovery.commit = r->root.commit;
    if (run->recovering && !r->reinstalling && !error && r->root.commit == IDENTITY_MISSING &&
        r->fstab != FSTAB_INVALID) {
        r->recovery.state = RECOVERY_INCOMPLETE;
        return run->expected_recovery ? INSTALL_CHANGED : repair_revalidate(run);
    }
    if (r->reinstalling && *target == TARGET_PRIVATE) {
        error = install_reinstall_prepare(&op, target, run->snapshot);
        if (error) return error;
        if (run->recovering) {
            if (r->prepared.action == REINSTALL_FRESH) return INSTALL_CHANGED;
            r->recovery.record = !memcmp(snapshot.version, "SZDONE02", 8) ? RECORD_DONE : RECORD_KEEP;
        }
    } else if (error) return error;
    else if (r->inspection != INSPECT_COMMITTED || r->fstab != FSTAB_VALID) {
        r->detail = r->fstab != FSTAB_VALID ? "Missing or inconsistent fstab" : "Missing or invalid installation commit";
        return INSTALL_ROOT;
    }
    if (r->detail) return INSTALL_ROOT;
    if (r->binding.profile > PROFILE_DESKTOP) return INSTALL_METADATA;
    begin(run, STAGE_SOURCE);
    *manifest = install_manifest_load(r->binding.profile);
    if (!*manifest) return INSTALL_SOURCE;
    if (run->expected_binding && memcmp(run->expected_binding, &r->binding, sizeof(r->binding))) return INSTALL_CHANGED;
    begin(run, STAGE_BOOT_SOURCE);
    *boot = install_boot_load();
    if (!*boot) return INSTALL_BOOT_SOURCE;
    install_binding_t expected;
    if (!install_boot_bind(*boot, r->plan, metadata, r->binding.profile, &expected) ||
        (r->reinstalling ? memcmp(expected.gpt, r->binding.gpt, sizeof(expected.gpt)) :
                           memcmp(&expected, &r->binding, sizeof(expected)))) {
        r->detail = "ISO boot files or GPT do not match the committed installation";
        return INSTALL_UNSAFE;
    }
    limine_config_t config;
    esp_file_t files[INSTALL_BOOT_FILES + 1];
    if (!boot_files(*boot, r->partuuid, &config, files)) return INSTALL_METADATA;
    op.files = files;
    if (r->reinstalling) {
        reinstall_snapshot_t *s = run->snapshot;
        uint8_t digest[32];
        if (!install_manifest_identity(*manifest, digest)) return INSTALL_SOURCE;
        if (r->prepared.action != REINSTALL_FRESH &&
            (memcmp(&expected, &s->destination, sizeof(expected)) || memcmp(digest, s->manifest, sizeof(digest)))) {
            r->detail = "Use the installation media that started this reinstall";
            return INSTALL_UNSAFE;
        }
        s->destination = expected;
        memcpy(s->manifest, digest, sizeof(digest));
        r->prepared.binding = expected;
    }
    if (!run->recovering && r->repairing) {
        /* The binding-only boot repair confirmation cannot authorize a
         * staged recovery or certify a system with a damaged runtime. */
        install_recovery_disk(&r->recovery, d, r->checked_disk);
        error = install_recovery_check(&op, *manifest, NULL, target, deployment_progress, RECOVER_NONE);
        if (error) return error;
        if (r->recovery.state != RECOVERY_REPAIRABLE && r->recovery.state != RECOVERY_VERIFIED) {
            r->detail = "Runtime needs repair; use --recover-check";
            return INSTALL_UNSAFE;
        }
    } else if (run->recovering) {
        error = install_recovery_check(&op, *manifest, run->snapshot, target, deployment_progress, run->operation);
        if (error) return error;
        if (r->recovery.state == RECOVERY_VERIFIED) return repair_revalidate(run);
        if (r->recovery.state == RECOVERY_RUNTIME || r->recovery.state == RECOVERY_ESP_THEN_RUNTIME) {
            if (!run->expected_recovery) return repair_revalidate(run);
            begin(run, STAGE_RESERVE);
            run->reservation = open(r->checked_disk, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
            if (run->reservation < 0) return INSTALL_OPEN;
            op.reservation = run->reservation;
            if (r->recovery.state == RECOVERY_ESP_THEN_RUNTIME)
                return install_repair_runtime_esp(&op, *manifest, target);
            return install_repair_runtime(&op, *manifest, target);
        }
    }
    if (r->reinstalling) {
        return install_reinstall_execute(&op, run->snapshot, run->expected_reinstall, *manifest,
                                         target, deployment_progress);
    }
    return install_repair_execute(&op, run->expected_binding || run->expected_recovery);
}

static install_error_t execute(run_t *run, install_mode_t mode, const char *disk,
                               const device_t *list, int count, install_target_t *target,
                               install_manifest_t **manifest, install_boot_t **boot, const install_account_t *account) {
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
            if (run->recovering) {
                install_recovery_disk(&r->recovery, d, disk);
                if (!run->inventory) {
                    run->inventory = list;
                    run->count = count;
                }
                if (r->inspection == INSPECT_UNRECOGNIZED) {
                    if (run->expected_recovery) return INSTALL_CHANGED;
                    error = install_recovery_blank(&r->recovery);
                    return error ? error : repair_revalidate(run);
                }
            }
            if (r->inspection != INSPECT_UNKNOWN) {
                if (mode == INSTALL_INSPECT) return INSTALL_OK;
                if (mode == INSTALL_VERIFY) return INSTALL_VERIFICATION;
                r->detail = "no matching SzpontOS GPT layout";
                return INSTALL_UNSAFE;
            }
            if (mode == INSTALL_VERIFY_ESP) return verify_esp(run, disk, boot);
            if (r->repairing || r->reinstalling) {
                if (!run->inventory) {
                    run->inventory = list;
                    run->count = count;
                }
                int reader = open(disk, O_RDONLY | O_NOFOLLOW);
                if (reader < 0) return INSTALL_OPEN;
                error = existing_system(run, d, list, count, target, boot, reader, manifest);
                run->snapshot = NULL;
                if (close(reader) && !error) return INSTALL_CLOSE;
                return error;
            }
            if (mode == INSTALL_VERIFY_ALL) {
                verify_esp(run, disk, boot);
                r->detail = NULL;
            }
            return inspect_root(run, target, mode == INSTALL_INSPECT ? NULL : manifest);
        }
        if (!d->is_partition) snprintf(r->checked_disk, sizeof(r->checked_disk), "/dev/%s", d->name);
        r->detail = plan_layout(d, run->layout, &r->plan, &r->refusal);
        if (r->detail) return INSTALL_UNSAFE;
        r->table = d->table;
        if (deploy || preflight) {
            begin(run, STAGE_TARGET);
            bool children = false;
            for (int i = 0; i < count; ++i) {
                if (list[i].disk != d) continue;
                children = true;
                if (!strcmp(list[i].mounted, "1")) {
                    r->refusal = REFUSAL_MOUNTED;
                    r->detail = "disk or child partition is mounted";
                    return INSTALL_UNSAFE;
                }
                if (!run->replace_partitions) r->refusal = REFUSAL_PARTITIONS;
                else if (strcmp(list[i].mounted, "0")) {
                    r->refusal = REFUSAL_MOUNT_UNKNOWN;
                    return INSTALL_UNSAFE;
                } else if (strcmp(list[i].mode, "rw") || !list[i].partition ||
                           !list[i].start || !list[i].size || list[i].sector != d->sector) {
                    r->detail = "Read-only partition or invalid partition geometry.";
                    return INSTALL_UNSAFE;
                }
            }
            if (r->refusal == REFUSAL_PARTITIONS) return INSTALL_EXISTING_NODES;
            if (run->replace_partitions && (!children || (strcmp(d->table, "gpt") && strcmp(d->table, "mbr"))))
                return INSTALL_CHANGED;
            if (install_target_check()) {
                r->refusal = REFUSAL_MOUNTPOINT;
                return INSTALL_TARGET;
            }
        }
    }
    if (deploy || preflight || mode == INSTALL_VERIFY_SOURCE) {
        begin(run, STAGE_SOURCE);
        *manifest = install_manifest_load(run->profile);
        if (!*manifest) return INSTALL_SOURCE;
        if (mode != INSTALL_DEPLOY) {
            /* Both profiles boot the same kernel, EFI loader and rescue archive. */
            begin(run, STAGE_BOOT_SOURCE);
            *boot = install_boot_load();
            if (!*boot) return INSTALL_BOOT_SOURCE;
        }
        if (mode == INSTALL_VERIFY_SOURCE) return INSTALL_OK;
    }
    if (deploy) {
        begin(run, STAGE_MOUNTPOINT);
        if (install_target_create(target)) {
            r->refusal = REFUSAL_MOUNTPOINT;
            return INSTALL_TARGET;
        }
    }

    int fd = -1;
    install_error_t error = INSTALL_OK;
    if (!preflight && mode != INSTALL_PLAN) {
        begin(run, STAGE_RESERVE);
        fd = open(disk, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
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
    if (!error && *boot && !install_boot_bind(*boot, r->plan, prepared.metadata, run->profile, &prepared.root.binding))
        error = INSTALL_METADATA;
    struct szpont_blk_fresh pin = {0};
    fresh_record_t fresh;
    prepared.root.account = account;
    prepared.root.config = &run->config;
    if (!error && deploy && !fresh_identity(&pin, r->plan, &prepared)) error = INSTALL_METADATA;
    if (!error && mode == INSTALL_UEFI && !install_fresh_begin(&fresh, &pin, d->model, full.esp_serial,
                                                              &prepared.root, *manifest))
        error = INSTALL_METADATA;
    if (!error && (deploy || preflight)) error = revalidate_inventory(run, d, &prepared);
    if (!error && fd >= 0) error = write_reserved(run, fd, d->name, &prepared, &full, deploy,
                                                 mode == INSTALL_UEFI ? &fresh : NULL);
    release_full(&full);
    if (deploy && fd >= 0) run->reservation = fd;
    else if (fd >= 0) {
        if (!error) begin(run, STAGE_CLOSE);
        if (close(fd) < 0 && !error) return INSTALL_CLOSE;
    }
    if (error || !deploy) return error;

    begin(run, STAGE_RESOLVE);
    r->detail = resolve_root(r, d->name, &prepared);
    if (r->detail) return INSTALL_ROOT;
    pin.map.generation = prepared.published_generation;
    pin.map.write_generation = prepared.published_write;
    if (ioctl(fd, mode == INSTALL_UEFI ? SZPONT_BLK_FRESH_START : SZPONT_BLK_FRESH_DEPLOY, &pin)) {
        r->detail = "Cannot validate reserved GPT and prepared Ext2 volumes";
        return INSTALL_CHANGED;
    }
    if (mode == INSTALL_UEFI) {
        int reader = open(disk, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (reader < 0) return INSTALL_OPEN;
        install_repair_t op = {.result = r, .reader = reader, .reservation = fd, .files = full.files,
                               .context = run, .stage = begin};
        error = install_fresh_execute(&op, &fresh, *manifest, target, deployment_progress, false);
        if (close(reader) && !error) return INSTALL_CLOSE;
        return error;
    }
    prepared.root.reservation = fd;
    strcpy(prepared.root.home_path, r->home_path);
    return install_deploy(*manifest, r->root_path, &prepared.root, false,
                          target, deployment_progress, run) ? INSTALL_DEPLOYMENT : INSTALL_OK;
}

install_result_t install_run(const install_request_t *request, install_progress_t progress, void *context) {
    return install_run_checked(request, progress, context, NULL, 0);
}

install_result_t install_run_checked(const install_request_t *request, install_progress_t progress, void *context,
                                     const device_t *inventory, int inventory_count) {
    run_t run = {.progress = progress, .context = context, .inventory = inventory, .count = inventory_count,
                 .reservation = -1};
    install_result_t *r = &run.result;
    r->recovery.commit = IDENTITY_UNCHECKED;
    r->esp = (install_esp_result_t){.check.status = CHECK_NOT_RUN, .cause = ESP_OK};
    r->root = (install_root_result_t){.check.status = CHECK_NOT_RUN, .inspection = INSPECT_UNKNOWN,
                                     .commit = IDENTITY_UNCHECKED, .fstab = FSTAB_UNCHECKED,
                                     .files = FILES_UNCHECKED};
    begin(&run, STAGE_REQUEST);
    r->error = INSTALL_INVALID_REQUEST;
    if (!request) return *r;
    if (request->profile != PROFILE_CLI && request->profile != PROFILE_DESKTOP) return *r;
    run.profile = request->profile;
    run.config = request->config ? *request->config : install_config_defaults();
    r->detail = install_config_error(&run.config);
    if (r->detail) return *r;
    run.layout = request->layout;
    install_mode_t mode = request->mode;
    if (mode < INSTALL_VERIFY_SOURCE || mode > INSTALL_RECOVER_APPLY) return *r;
    if (request->replace_partitions) {
        if (!inventory || inventory_count <= 0 || (mode != INSTALL_PREFLIGHT && mode != INSTALL_UEFI)) return *r;
        run.replace_partitions = true;
    }
    const char *path = request->disk;
    char disk[sizeof("/dev/") + sizeof(((device_t *)0)->name)];
    if (mode == INSTALL_VERIFY_SOURCE) {
        if (path) return *r;
    } else {
        if (!path || strncmp(path, "/dev/", 5) || !install_valid_name(path + 5)) return *r;
        strcpy(disk, path);
    }
    run.recovering = mode == INSTALL_RECOVER_CHECK || mode == INSTALL_RECOVER_APPLY;
    if (mode == INSTALL_RECOVER_APPLY) {
        if (!inventory || inventory_count <= 0 || !request->expected_recovery || !request->confirm_recovery ||
            strcmp(request->confirm_recovery, disk) || (request->operation != RECOVER_ESP && request->operation != RECOVER_RUNTIME &&
            request->operation != RECOVER_RESUME && request->operation != RECOVER_CLEANUP) ||
            request->expected_recovery->allowed != (unsigned)request->operation) return *r;
        run.expected_recovery = request->expected_recovery;
        run.operation = request->operation;
    } else if (request->expected_recovery || request->confirm_recovery || request->operation) return *r;
    r->repairing = run.recovering || mode == INSTALL_REPAIR_CHECK || mode == INSTALL_REPAIR_BOOT;
    r->reinstalling = mode == INSTALL_REINSTALL_CHECK || mode == INSTALL_REINSTALL_KEEP_HOME;
    if (r->repairing || r->reinstalling) strcpy(r->checked_disk, disk);
    if ((r->reinstalling || run.recovering) && (request->account || request->config || request->layout.separate_home ||
        request->layout.use_all || request->layout.root_mib)) return *r;
    if (mode == INSTALL_REINSTALL_KEEP_HOME) {
        if (!inventory || inventory_count <= 0 || !request->expected_reinstall || !request->confirm_reinstall ||
            strcmp(request->confirm_reinstall, disk)) return *r;
        run.expected_reinstall = request->expected_reinstall;
    } else if (request->expected_reinstall || request->confirm_reinstall) return *r;
    if (mode == INSTALL_REPAIR_BOOT) {
        if (!inventory || inventory_count <= 0 || !request->expected_binding || !request->confirm_repair ||
            strcmp(request->confirm_repair, disk)) return *r;
        run.expected_binding = request->expected_binding;
    } else if (request->confirm_repair || request->expected_binding) return *r;
    if (mode >= INSTALL_WRITE_GPT && mode <= INSTALL_UEFI) {
        if (!request->confirm_erase || strcmp(disk, request->confirm_erase)) return *r;
        if (geteuid() != 0) {
            r->error = INSTALL_PERMISSION;
            return *r;
        }
    } else if (request->confirm_erase) return *r;
    if ((r->repairing || r->reinstalling) && geteuid()) {
        r->error = INSTALL_PERMISSION;
        return *r;
    }
    install_account_t administrator = {0};
    if (mode == INSTALL_DEPLOY || mode == INSTALL_UEFI) {
        if (request->account) administrator = *request->account;
        if (!request->account || !install_account_valid(&administrator)) {
            r->detail = "A valid administrator account is required";
            return *r;
        }
    }

    r->error = INSTALL_OK;
    device_t *list = NULL;
    int count = 0;
    if (mode != INSTALL_VERIFY_SOURCE) {
        begin(&run, STAGE_PLAN);
        bool strict = inspecting(mode) || mode == INSTALL_PREFLIGHT || mode == INSTALL_DEPLOY || mode == INSTALL_UEFI;
        count = enumerate(&list, request->inventory_warning, strict ? INVENTORY_STRICT : INVENTORY_RELAXED, r);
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
    r->error = inventory_matches(&run, list, count)
        ? execute(&run, mode, disk, list, count, &target, &manifest, &boot,
                  administrator.name[0] ? &administrator : NULL) : INSTALL_CHANGED;
    install_stage_t last = r->stage;
    begin(&run, STAGE_CLEANUP);
    int cleanup = install_target_release(&target);
    if (run.reservation >= 0 && close(run.reservation) && !r->error) r->error = INSTALL_CLOSE;
    r->cleanup = cleanup || target == TARGET_MOUNTED || r->error == INSTALL_CLEANUP ? CLEANUP_FAILED : CLEANUP_OK;
    install_boot_release(boot);
    free(manifest);
    free(list);
    if (inspecting(mode) && (cleanup || r->error == INSTALL_CLEANUP)) {
        r->root = (install_root_result_t){
            .check = {.status = CHECK_ERROR, .stage = STAGE_CLEANUP, .error = INSTALL_CLEANUP},
            .commit = IDENTITY_UNCHECKED, .inspection = INSPECT_UNKNOWN,
            .fstab = FSTAB_UNCHECKED, .files = FILES_UNCHECKED
        };
        r->inspection = INSPECT_UNKNOWN;
        r->fstab = FSTAB_UNCHECKED;
        r->files = FILES_UNCHECKED;
        r->error = INSTALL_CLEANUP;
    } else if (cleanup && !r->error) r->error = INSTALL_CLEANUP;
    else r->stage = last;
    if (mode == INSTALL_VERIFY_ALL && r->esp.check.status != CHECK_NOT_RUN) aggregate_checks(r);
    if (run.recovering && r->error) {
        r->recovery.allowed = RECOVER_NONE;
        r->recovery.state = RECOVERY_UNKNOWN;
    }
    if (r->error && r->reinstalling && r->prepared.action == REINSTALL_FINALIZE)
        r->state = DISK_COMMITTED_PENDING;
    if (!r->error) {
        if (mode == INSTALL_RECOVER_CHECK) r->recovery.allowed = install_recovery_operation(r->recovery.state);
        if (mode == INSTALL_WRITE_GPT) r->state = DISK_GPT_VERIFIED;
        if (mode == INSTALL_PREPARE) r->state = DISK_PREPARED;
        if (mode == INSTALL_DEPLOY) r->state = DISK_DEPLOYED;
        if (mode == INSTALL_UEFI || mode == INSTALL_REINSTALL_KEEP_HOME) r->state = DISK_INSTALL_VERIFIED;
        if (mode == INSTALL_REPAIR_BOOT) r->state = DISK_REPAIRED;
        if (mode == INSTALL_RECOVER_APPLY) {
            if (r->recovery.state == RECOVERY_REINSTALL_ESP) r->state = DISK_COMMITTED_PENDING;
            else if (r->recovery.state == RECOVERY_FRESH_ESP) r->state = DISK_FRESH_PENDING;
            else if (r->recovery.state == RECOVERY_ESP_THEN_RUNTIME) r->state = DISK_RUNTIME_PENDING;
            else r->state = run.operation == RECOVER_ESP ? DISK_REPAIRED : DISK_INSTALL_VERIFIED;
        }
    }
    return *r;
}

