#define _POSIX_C_SOURCE 200809L
#include "install_reinstall.h"
#include <crypt.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/szpont_block.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* The managed GPT starts ESP at 1 MiB. Use its alignment gap, outside both
 * GPT copies and all filesystems, for a single durable retry record. Never
 * overwrite the only copy during a retry. No password hashes enter UI IPC. */
enum { JOURNAL_BYTES = 16384 };
typedef union {
    struct { reinstall_snapshot_t data; uint8_t digest[32]; } record;
    uint8_t bytes[JOURNAL_BYTES];
} journal_t;
_Static_assert(sizeof(journal_t) == JOURNAL_BYTES, "retry record exceeds alignment slot");

static off_t slot(layout_t p) { return p.esp_start * p.sector - JOURNAL_BYTES; }

static bool saved(const journal_t *j) {
    uint8_t digest[32];
    return !memcmp(j->record.data.version, "SZKEEP01", 8) &&
           !blake2b256(digest, &j->record.data, sizeof(j->record.data)) &&
           !memcmp(digest, j->record.digest, sizeof(digest));
}

install_error_t install_reinstall_prepare(const install_repair_t *op, install_target_t *target,
                                          reinstall_snapshot_t *s) {
    install_result_t *r = op->result;
    install_reinstall_target_t *t = &r->prepared;
    layout_t p = r->plan;
    journal_t j;
    if (!p.home_end || slot(p) < (off_t)(p.usable_start * p.sector) ||
        pread(op->reader, j.bytes, sizeof(j), slot(p)) != sizeof(j)) return INSTALL_METADATA;
    if (r->inspection == INSPECT_COMMITTED) {
        if (r->detail || r->fstab != FSTAB_VALID || !s->accounts.count) return INSTALL_ROOT;
        if (memcmp(j.bytes, "SZKEEP01", 8) && memcmp(j.bytes, (uint8_t[JOURNAL_BYTES]){0}, sizeof(j))) {
            r->detail = "Reinstallation recovery area already in use";
            return INSTALL_UNSAFE;
        }
        memcpy(s->version, "SZKEEP01", 8);
        s->original = r->binding;
    } else {
        /* Only resume our own interrupted transaction. The destination UUID
         * is present even while the primary superblock is unpublished. */
        uint8_t uuid[16];
        if (!saved(&j) || r->root.commit == IDENTITY_VALID ||
            pread(op->reader, uuid, 16, p.root_start * p.sector + 1024 + 104) != 16 ||
            memcmp(uuid, j.record.data.root_uuid, 16) || !memcmp(uuid, (uint8_t[16]){0}, 16)) {
            r->detail = "No completed installation or matching interrupted reinstall";
            return INSTALL_ROOT;
        }
        *s = j.record.data;
        if (install_config_error(&s->config) || !install_retry_home(r, target, s)) {
            r->detail = "Recovery data does not match /home";
            return INSTALL_ROOT;
        }
        r->detail = NULL;
        r->binding = s->original;
        t->retry = true;
    }
    uint8_t checksum[32];
    if (memcmp(s->original.version, "SZBIND01", 8) || s->original.profile > PROFILE_DESKTOP ||
        blake2b256(checksum, &s->original, offsetof(install_binding_t, checksum)) ||
        memcmp(checksum, s->original.checksum, sizeof(checksum)) ||
        blake2b256(t->snapshot, s, sizeof(*s))) {
        r->detail = "Invalid installation binding";
        return INSTALL_ROOT;
    }
    strcpy(t->disk, r->checked_disk);
    strcpy(t->root, r->root_path);
    strcpy(t->home, r->home_path);
    strcpy(t->home_partuuid, r->home_partuuid);
    t->generation = op->disk->generation;
    t->write_generation = op->disk->write_generation;
    size_t used = 0;
    for (unsigned i = 0; i < s->accounts.count; ++i) {
        int n = snprintf(t->accounts + used, sizeof(t->accounts) - used, "%s%s %u:%u", i ? ", " : "",
                         s->accounts.users[i].name, s->accounts.users[i].uid, s->accounts.users[i].gid);
        if (n < 0 || (size_t)n >= sizeof(t->accounts) - used) return INSTALL_METADATA;
        used += n;
    }
    return INSTALL_OK;
}

static bool store(int fd, off_t offset, const void *data, size_t size) {
    uint8_t check[JOURNAL_BYTES];
    return size <= sizeof(check) && pwrite(fd, data, size, offset) == (ssize_t)size && !fsync(fd) &&
           pread(fd, check, size, offset) == (ssize_t)size && !memcmp(check, data, size);
}

static install_error_t reserve(const install_repair_t *op, int fd) {
    struct szpont_blk_layout pin = {.generation = op->disk->generation, .replace = SZPONT_BLK_KEEP_GPT};
    if (ioctl(fd, SZPONT_BLK_RESERVE_LAYOUT, &pin)) return errno == EAGAIN ? INSTALL_CHANGED : INSTALL_RESERVATION;
    uint8_t current[INSTALL_GPT_MAX];
    layout_t p = op->result->plan;
    if (install_repair_read_gpt(fd, p, current) ||
        memcmp(current, op->metadata, (p.usable_start + p.total - p.usable_end) * p.sector)) return INSTALL_CHANGED;
    return INSTALL_OK;
}

/* Whole-disk ownership must be dropped while Ext2 is mounted. Reacquire
 * between the read-only verification pass and publication of the marker. */
static bool before_commit(const void *context) {
    const install_repair_t *op = context;
    install_result_t *r = op->result;
    op->stage(op->context, STAGE_REVALIDATE);
    int fd = open(r->checked_disk, O_RDWR | O_NOFOLLOW);
    if (fd < 0) return false;
    bool ok = !reserve(op, fd);
    if (ok) {
        op->stage(op->context, STAGE_VERIFY_ESP);
        r->cause.esp = install_esp_verify(op->reader, r->plan, op->files, INSTALL_BOOT_FILES + 1, &r->esp_mismatch);
        ok = r->cause.esp == ESP_OK;
    }
    return !close(fd) && ok;
}

static install_error_t format(const install_repair_t *op, int fd, const reinstall_snapshot_t *s,
                              ext2_context_t *root, const esp_image_t *esp) {
    install_result_t *r = op->result;
    layout_t p = r->plan;
    journal_t j = {0};
    j.record.data = *s;
    if (blake2b256(j.record.digest, s, sizeof(*s))) return INSTALL_METADATA;
    r->state = DISK_INCOMPLETE;
    if (!r->prepared.retry && !store(fd, slot(p), j.bytes, sizeof(j))) {
        r->detail = "Cannot persist reinstall recovery record";
        return INSTALL_METADATA;
    }
    op->stage(op->context, STAGE_EXT2);
    uint8_t unpublished[4096] = {0};
    memcpy(unpublished + 1024 + 104, s->root_uuid, 16);
    if (!store(fd, p.root_start * p.sector, unpublished, sizeof(unpublished))) return INSTALL_EXT2_ERROR;
    r->cause.ext2 = install_ext2_write_prepared_disk(fd, root);
    if (r->cause.ext2 != EXT2_OK) return INSTALL_EXT2_ERROR;
    op->stage(op->context, STAGE_ESP);
    r->cause.esp = install_esp_write_image(fd, esp);
    if (r->cause.esp != ESP_OK) return INSTALL_ESP_ERROR;
    op->stage(op->context, STAGE_SYNC_ESP);
    r->cause.esp = install_esp_sync_image(fd, esp);
    if (r->cause.esp != ESP_OK) return INSTALL_ESP_ERROR;
    op->stage(op->context, STAGE_VERIFY_ESP);
    r->cause.esp = install_esp_verify(op->reader, p, op->files, INSTALL_BOOT_FILES + 1, &r->esp_mismatch);
    return r->cause.esp == ESP_OK ? INSTALL_OK : INSTALL_ESP_ERROR;
}

install_error_t install_reinstall_execute(const install_repair_t *op, reinstall_snapshot_t *s,
    const install_reinstall_target_t *expected, const install_manifest_t *manifest,
    install_target_t *target, deploy_progress_t progress) {
    install_result_t *r = op->result;
    if (expected && memcmp(expected, &r->prepared, sizeof(*expected))) return INSTALL_CHANGED;
    op->stage(op->context, STAGE_PREFLIGHT);
    r->cause.ext2 = install_ext2_geometry(r->plan, &r->geometry);
    if (r->cause.ext2 != EXT2_OK) return INSTALL_EXT2_ERROR;
    if (!install_requirements(manifest, true, &r->requirements)) return INSTALL_METADATA;
    uint64_t reserved = install_ext2_reserved_blocks(r->geometry);
    if (r->geometry.free_blocks <= reserved) return INSTALL_CAPACITY;
    r->available_blocks = r->geometry.free_blocks - reserved;
    if (!install_capacity_ok(r->requirements, r->available_blocks, r->geometry.free_inodes)) return INSTALL_CAPACITY;
    uint32_t serial;
    if (getentropy(&serial, sizeof(serial))) return INSTALL_METADATA;
    ext2_context_t *root = NULL;
    r->cause.ext2 = r->prepared.retry ? install_ext2_resume(r->plan, s->root_uuid, &root) :
                                        install_ext2_prepare(r->plan, &root);
    if (r->cause.ext2 != EXT2_OK) return INSTALL_EXT2_ERROR;
    install_ext2_uuid(root, s->root_uuid);
    op->stage(op->context, STAGE_PREPARE_ESP);
    esp_image_t *esp = NULL;
    r->cause.esp = install_esp_prepare_image(r->plan, serial, op->files, INSTALL_BOOT_FILES + 1, &esp);
    install_error_t error = r->cause.esp == ESP_OK ? INSTALL_OK : INSTALL_ESP_ERROR;
    if (!memcmp(s->root_uuid, s->home_uuid, 8)) error = INSTALL_METADATA;
    if (!error) {
        op->stage(op->context, STAGE_RESERVE);
        int fd = open(r->checked_disk, O_RDWR | O_NOFOLLOW);
        if (fd < 0) error = INSTALL_OPEN;
        else {
            error = reserve(op, fd);
            if (!error) {
                op->stage(op->context, STAGE_REVALIDATE);
                error = op->revalidate(op->context);
            }
            if (!error && expected) error = format(op, fd, s, root, esp);
            if (close(fd) && !error) error = INSTALL_CLOSE;
        }
    }
    install_esp_release_image(esp);
    install_ext2_release(root);
    if (error || !expected) return error;

    install_root_t dest = {.preserved = &s->accounts, .config = &s->config, .binding = r->prepared.binding,
                           .before_commit = before_commit, .commit_context = op};
    memcpy(dest.ext2_uuid, s->root_uuid, 16);
    memcpy(dest.home_uuid, s->home_uuid, 16);
    strcpy(dest.partuuid, r->partuuid);
    strcpy(dest.home_path, r->home_path);
    strcpy(dest.home_partuuid, r->home_partuuid);
    if (install_deploy(manifest, r->root_path, &dest, true, target, progress, op->context))
        return INSTALL_DEPLOYMENT;

    /* The new root is now committed. Erase only our own recovery record. */
    int fd = open(r->checked_disk, O_RDWR | O_NOFOLLOW);
    journal_t j;
    if (fd < 0) return INSTALL_CLEANUP;
    bool cleared = !reserve(op, fd) && pread(fd, j.bytes, sizeof(j), slot(r->plan)) == sizeof(j) &&
        saved(&j) && !memcmp(&j.record.data, s, sizeof(*s)) &&
        store(fd, slot(r->plan), (uint8_t[JOURNAL_BYTES]){0}, sizeof(j));
    return close(fd) || !cleared ? INSTALL_CLEANUP : INSTALL_OK;
}
