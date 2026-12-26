#define _POSIX_C_SOURCE 200809L
#include "install_reinstall.h"
#include "install_recovery.h"
#include <crypt.h>
#include <errno.h>
#include <linux/szpont_block.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* SZKEEP02 is immutable until the destination has been committed and read
 * back. SZDONE02 authorizes sector-wise erasure, header sector last. Its
 * complete payload can be reconstructed from the verified destination. */
enum { JOURNAL_BYTES = SZPONT_REINSTALL_JOURNAL_BYTES };
typedef union {
    struct { uint8_t digest[32]; reinstall_snapshot_t data; } record;
    uint8_t bytes[JOURNAL_BYTES];
} journal_t;
_Static_assert(sizeof(journal_t) == JOURNAL_BYTES, "retry record exceeds alignment slot");
_Static_assert(offsetof(journal_t, record.data.esp_id) == SZPONT_REINSTALL_IDS_OFFSET &&
               offsetof(journal_t, record.data.root_id) == SZPONT_REINSTALL_IDS_OFFSET + 37 &&
               offsetof(journal_t, record.data.home_id) == SZPONT_REINSTALL_IDS_OFFSET + 74,
               "kernel recovery identity layout");
static const journal_t empty;

static off_t slot(layout_t p) { return p.esp_start * p.sector - JOURNAL_BYTES; }

static bool encode(journal_t *j, const reinstall_snapshot_t *s) {
    memset(j, 0, sizeof(*j));
    j->record.data = *s;
    /* DONE may lose every sector except the first. The verified destination
     * supplies its binding again, so use its redundant checksum to retain
     * the source journal identity across a partial scrub. Zero preserves
     * the exact pre-journal wire image. */
    if (!memcmp(s->version, "SZDONE02", 8))
        for (unsigned i = 0; i < 32; ++i)
            j->record.data.destination.checksum[i] ^= s->account_journal[i];
    return !blake2b256(j->record.digest, j->bytes + 32, sizeof(*j) - 32);
}

static bool matches(const journal_t *j, const reinstall_snapshot_t *s, size_t sector) {
    journal_t expected;
    if (!encode(&expected, s)) return false;
    bool clearing = !memcmp(s->version, "SZDONE02", 8);
    for (size_t i = 0; i < sizeof(*j); i += sector) {
        if (!memcmp(j->bytes + i, expected.bytes + i, sector)) continue;
        if (!clearing || !i || memcmp(j->bytes + i, empty.bytes, sector)) return false;
    }
    return true;
}

static bool binding_valid(const install_binding_t *b) {
    uint8_t digest[32];
    return !memcmp(b->version, "SZBIND01", 8) && b->profile <= PROFILE_DESKTOP &&
           !blake2b256(digest, b, offsetof(install_binding_t, checksum)) &&
           !memcmp(digest, b->checksum, sizeof(digest));
}

static bool read_slot(const install_repair_t *op, journal_t *j) {
    return pread(op->reader, j, sizeof(*j), slot(op->result->plan)) == sizeof(*j);
}

/* A nonempty slot stays untrusted until recover() checks the complete record
 * against the mounted volumes, including partially scrubbed DONE sectors. */
install_record_t install_reinstall_probe(const install_repair_t *op, uint8_t digest[32]) {
    journal_t j;
    layout_t p = op->result->plan;
    if (slot(p) < (off_t)(p.usable_start * p.sector) || !read_slot(op, &j) ||
        blake2b256(digest, &j, sizeof(j))) return RECORD_UNCHECKED;
    if (!memcmp(j.bytes + 32, SZPONT_FRESH_MAGIC, 8)) return RECORD_FRESH;
    return !memcmp(&j, &empty, sizeof(j)) ? RECORD_EMPTY : RECORD_INVALID;
}

static bool same_ids(const install_repair_t *op, const reinstall_snapshot_t *s) {
    const install_result_t *r = op->result;
    return !strncmp(s->esp_id, op->esp->partuuid, sizeof(s->esp_id)) &&
           !strncmp(s->root_id, r->partuuid, sizeof(s->root_id)) &&
           !strncmp(s->home_id, r->home_partuuid, sizeof(s->home_id));
}

static bool distinct(const reinstall_snapshot_t *s) {
    return memcmp(s->previous_uuid, empty.bytes, 16) && memcmp(s->root_uuid, empty.bytes, 16) &&
           memcmp(s->home_uuid, empty.bytes, 16) && memcmp(s->previous_uuid, s->root_uuid, 8) &&
           memcmp(s->previous_uuid, s->home_uuid, 8) && memcmp(s->root_uuid, s->home_uuid, 8);
}

static bool volumes(const install_repair_t *op, const reinstall_snapshot_t *s, const uint8_t root[16]) {
    layout_t p = op->result->plan;
    uint8_t uuid[16];
    return pread(op->reader, uuid, 16, p.root_start * p.sector + 1128) == 16 && !memcmp(uuid, root, 16) &&
           pread(op->reader, uuid, 16, p.root_end * p.sector + 1128) == 16 && !memcmp(uuid, s->home_uuid, 16);
}

static bool recover(const install_repair_t *op, install_target_t *target, reinstall_snapshot_t *s,
                    journal_t *j) {
    install_result_t *r = op->result;
    layout_t p = r->plan;
    reinstall_snapshot_t *saved = &j->record.data;
    reinstall_snapshot_t rebuilt;
    bool clearing = !memcmp(saved->version, "SZDONE02", 8);
    bool committed = r->inspection == INSPECT_COMMITTED;
    if (clearing) {
        if (!committed) return false;
        /* Only the first logical sector must survive a partial scrub. */
        rebuilt = *s;
        rebuilt.original = saved->original;
        memcpy(rebuilt.previous_uuid, saved->previous_uuid, 16);
        memcpy(rebuilt.root_uuid, s->previous_uuid, 16);
        rebuilt.destination = r->binding;
        for (unsigned i = 0; i < 32; ++i)
            rebuilt.account_journal[i] = saved->destination.checksum[i] ^ r->binding.checksum[i];
        memcpy(rebuilt.manifest, saved->manifest, 32);
        memcpy(rebuilt.version, "SZDONE02", 8);
        if (!matches(j, &rebuilt, p.sector)) return false;
        saved = &rebuilt;
    } else if (memcmp(saved->version, "SZKEEP02", 8) || !matches(j, saved, p.sector)) return false;
    if (!distinct(saved) || !same_ids(op, saved) || !binding_valid(&saved->original) ||
        !binding_valid(&saved->destination) || saved->original.profile != saved->destination.profile ||
        install_config_error(&saved->config)) return false;

    r->prepared.action = REINSTALL_RESUME;
    if (committed) {
        bool old = !memcmp(s->previous_uuid, saved->previous_uuid, 16);
        const install_binding_t *binding = old ? &saved->original : &saved->destination;
        if ((!old && memcmp(s->previous_uuid, saved->root_uuid, 16)) ||
            memcmp(binding, &r->binding, sizeof(*binding)) || memcmp(s->home_uuid, saved->home_uuid, 16) ||
            memcmp(s->account_journal, old ? saved->account_journal : empty.bytes, 32) ||
            memcmp(&s->accounts, &saved->accounts, sizeof(s->accounts)) ||
            memcmp(&s->config, &saved->config, sizeof(s->config))) return false;
        if (!old) r->prepared.action = REINSTALL_FINALIZE;
    } else {
        /* An unreadable mount is not proof of an interrupted format. Only
         * accept the exact unpublished block, or a positively absent marker. */
        if (r->inspection == INSPECT_UNKNOWN) {
            uint8_t block[4096], unpublished[4096] = {0};
            memcpy(unpublished + 1128, saved->root_uuid, 16);
            if (pread(op->reader, block, sizeof(block), p.root_start * p.sector) != sizeof(block) ||
                memcmp(block, unpublished, sizeof(block))) return false;
        } else if (r->root.commit != IDENTITY_MISSING) return false;
        if (!volumes(op, saved, saved->root_uuid)) return false;
        *s = *saved;
        if (!install_retry_home(r, target, s, op->reservation) || memcmp(s, saved, sizeof(*s))) return false;
    }
    *s = *saved;
    r->binding = s->original;
    r->detail = NULL;
    return true;
}

install_error_t install_reinstall_prepare(const install_repair_t *op, install_target_t *target,
                                          reinstall_snapshot_t *s) {
    install_result_t *r = op->result;
    install_reinstall_target_t *t = &r->prepared;
    layout_t p = r->plan;
    journal_t j;
    if (!p.home_end || slot(p) < (off_t)(p.usable_start * p.sector) ||
        !read_slot(op, &j)) return INSTALL_METADATA;
    strcpy(s->esp_id, op->esp->partuuid);
    strcpy(s->root_id, r->partuuid);
    strcpy(s->home_id, r->home_partuuid);
    if (r->inspection == INSPECT_COMMITTED && (r->detail || r->fstab != FSTAB_VALID ||
        !s->accounts.count || !binding_valid(&r->binding))) return INSTALL_ROOT;
    if (!memcmp(&j, &empty, sizeof(j))) {
        if (r->inspection != INSPECT_COMMITTED) return INSTALL_ROOT;
        memcpy(s->version, "SZKEEP02", 8);
        s->original = r->binding;
        t->action = REINSTALL_FRESH;
    } else if (!recover(op, target, s, &j)) {
        r->detail = "Unrecognized or inconsistent reinstall record; refusing writes";
        return INSTALL_UNSAFE;
    }
    strcpy(t->disk, r->checked_disk);
    strcpy(t->root, r->root_path);
    strcpy(t->home, r->home_path);
    strcpy(t->home_partuuid, r->home_partuuid);
    t->generation = op->disk->generation;
    t->write_generation = op->disk->write_generation;
    t->pending_accounts = memcmp(s->account_journal, empty.bytes, 32) != 0;
    size_t used = 0;
    for (unsigned i = 0; i < s->accounts.count; ++i) {
        int n = snprintf(t->accounts + used, sizeof(t->accounts) - used, "%s%s %u:%u", i ? ", " : "",
                         s->accounts.users[i].name, s->accounts.users[i].uid, s->accounts.users[i].gid);
        if (n < 0 || (size_t)n >= sizeof(t->accounts) - used) return INSTALL_METADATA;
        used += n;
    }
    return INSTALL_OK;
}

static bool store(const install_repair_t *op, int fd, off_t offset, const void *data, size_t size) {
    uint8_t check[JOURNAL_BYTES];
    return size <= sizeof(check) && pwrite(fd, data, size, offset) == (ssize_t)size && !fsync(fd) &&
           pread(op->reader, check, size, offset) == (ssize_t)size && !memcmp(check, data, size);
}

static bool same_gpt(const install_repair_t *op) {
    uint8_t current[INSTALL_GPT_MAX];
    layout_t p = op->result->plan;
    return !install_repair_read_gpt(op->reservation, p, current) &&
           !memcmp(current, op->metadata, (p.usable_start + p.total - p.usable_end) * p.sector);
}

install_error_t install_reinstall_reserve(const install_repair_t *op) {
    install_result_t *r = op->result;
    layout_t p = r->plan;
    struct szpont_blk_reinstall pin = {
        .generation = op->disk->generation, .write_generation = op->disk->write_generation,
        .sector_size = p.sector, .sector_count = p.total,
        .esp = {.start_lba = p.esp_start, .end_lba = p.root_start},
        .root = {.start_lba = p.root_start, .end_lba = p.root_end},
        .home = {.start_lba = p.root_end, .end_lba = p.home_end}
    };
    memcpy(pin.disk_guid, op->metadata + p.sector + 56, sizeof(pin.disk_guid));
    memcpy(&pin.entries_crc, op->metadata + p.sector + 88, sizeof(pin.entries_crc));
    memcpy(pin.esp.partuuid, op->esp->partuuid, sizeof(pin.esp.partuuid));
    memcpy(pin.root.partuuid, r->partuuid, sizeof(pin.root.partuuid));
    memcpy(pin.home.partuuid, r->home_partuuid, sizeof(pin.home.partuuid));
    if (ioctl(op->reservation, SZPONT_BLK_RESERVE_REINSTALL, &pin)) {
        r->detail = "Cannot protect existing GPT, home and reinstall record";
        return errno == EAGAIN ? INSTALL_CHANGED : INSTALL_RESERVATION;
    }
    return same_gpt(op) ? INSTALL_OK : INSTALL_CHANGED;
}

typedef struct {
    const install_repair_t *op;
    const reinstall_snapshot_t *snapshot;
} transaction_t;

static bool owned(const transaction_t *tx) {
    journal_t j;
    return volumes(tx->op, tx->snapshot, tx->snapshot->root_uuid) && read_slot(tx->op, &j) &&
           matches(&j, tx->snapshot, tx->op->result->plan.sector);
}

/* The same reservation spans both passes. DEPLOY excludes raw writes. */
static bool before_commit(const void *context) {
    const transaction_t *tx = context;
    const install_repair_t *op = tx->op;
    install_result_t *r = op->result;
    op->stage(op->context, STAGE_REVALIDATE);
    bool ok = same_gpt(op) && owned(tx);
    if (ok) {
        op->stage(op->context, STAGE_VERIFY_ESP);
        r->cause.esp = install_esp_verify(op->reader, r->plan, op->files, INSTALL_BOOT_FILES + 1, &r->esp_mismatch);
        ok = r->cause.esp == ESP_OK;
    }
    return ok;
}

static void published(const void *context) {
    const transaction_t *tx = context;
    tx->op->result->state = DISK_COMMITTED_PENDING;
}

static install_error_t format(const install_repair_t *op, int fd, const reinstall_snapshot_t *s,
                              ext2_context_t *root, const esp_image_t *esp) {
    install_result_t *r = op->result;
    layout_t p = r->plan;
    journal_t j;
    bool fresh = r->prepared.action == REINSTALL_FRESH;
    const uint8_t *uuid = r->inspection == INSPECT_COMMITTED ? s->previous_uuid : s->root_uuid;
    if (!volumes(op, s, uuid) || !read_slot(op, &j) ||
        (fresh ? memcmp(&j, &empty, sizeof(j)) != 0 : !matches(&j, s, p.sector))) return INSTALL_CHANGED;
    if (!fresh && fsync(fd)) return INSTALL_METADATA;
    if (fresh && !encode(&j, s)) return INSTALL_METADATA;
    r->state = DISK_INCOMPLETE;
    if (fresh && !store(op, fd, slot(p), j.bytes, sizeof(j))) {
        r->detail = "Cannot persist reinstall recovery record";
        return INSTALL_METADATA;
    }
    op->stage(op->context, STAGE_EXT2);
    uint8_t unpublished[4096] = {0};
    memcpy(unpublished + 1128, s->root_uuid, 16);
    if (!store(op, fd, p.root_start * p.sector, unpublished, sizeof(unpublished))) return INSTALL_EXT2_ERROR;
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

static bool scrub(const install_repair_t *op, int fd, reinstall_snapshot_t *s) {
    layout_t p = op->result->plan;
    journal_t j;
    if (memcmp(s->version, "SZDONE02", 8)) {
        memcpy(s->version, "SZDONE02", 8);
        if (!encode(&j, s) || !store(op, fd, slot(p), j.bytes, p.sector)) return false;
    }
    return store(op, fd, slot(p) + p.sector, empty.bytes, sizeof(j) - p.sector) &&
           store(op, fd, slot(p), empty.bytes, p.sector) && read_slot(op, &j) && !memcmp(&j, &empty, sizeof(j));
}

static install_error_t finalize(const transaction_t *tx, reinstall_snapshot_t *s, bool write,
                                const install_manifest_t *manifest, const install_root_t *dest,
                                install_target_t *target, deploy_progress_t progress) {
    const install_repair_t *op = tx->op;
    install_result_t *r = op->result;
    int fd = op->reservation;
    bool repair = r->recovery.state == RECOVERY_REINSTALL_ESP;
    if (ioctl(fd, SZPONT_BLK_REINSTALL_FINAL, NULL)) return INSTALL_RESERVATION;
    if (!install_verify_reinstall(manifest, r->root_path, dest, target, progress, op->context)) {
        r->recovery.manifest = FILES_FAILED;
        return INSTALL_VERIFICATION;
    }
    op->stage(op->context, STAGE_REVALIDATE);
    install_error_t error = op->revalidate(op->context);
    if (!error && (!same_gpt(op) || !owned(tx) || !install_manifest_current(manifest, s->destination.profile)))
        error = INSTALL_CHANGED;
    if (!error) {
        op->stage(op->context, STAGE_VERIFY_ESP);
        r->cause.esp = install_esp_verify(op->reader, r->plan, op->files, INSTALL_BOOT_FILES + 1, &r->esp_mismatch);
        if (repair && r->cause.esp == ESP_OK) return INSTALL_CHANGED;
        if (r->cause.esp != (repair ? ESP_MISMATCH : ESP_OK)) error = INSTALL_ESP_ERROR;
    }
    if (!error && r->prepared.action == REINSTALL_FINALIZE) {
        r->recovery.manifest = FILES_MATCH;
        if (!install_recovery_authorized(op)) return INSTALL_CHANGED;
    }
    /* Never fall through to scrub, even after successful readback. */
    if (repair) {
        if (error) return error;
        if (r->prepared.action != REINSTALL_FINALIZE || (write && !op->expected_recovery)) return INSTALL_UNSAFE;
        error = install_repair_execute(op, write);
        if (error || !write) return error;
        op->stage(op->context, STAGE_REVALIDATE);
        /* Only our ESP writes may have advanced the generation. Recheck
         * the exact journal bytes too, including any already erased sectors. */
        if (!op->checkpoint(op->context)) return INSTALL_ENUMERATION;
        if (!same_gpt(op) || !install_recovery_authorized(op)) return INSTALL_CHANGED;
        return op->revalidate(op->context);
    }
    if (!error && write) {
        op->stage(op->context, STAGE_CLEAR_RECOVERY);
        if (ioctl(fd, SZPONT_BLK_REINSTALL_CLEANUP, NULL) || fsync(fd) || !scrub(op, fd, s)) error = INSTALL_CLEANUP;
    }
    return error;
}

/* Repeat the read-only pass before granting format access. After a previous
 * format the immutable KEEP record is authoritative and only home remains. */
static bool source_matches(const install_repair_t *op, install_target_t *target, const reinstall_snapshot_t *s) {
    install_result_t check = *op->result;
    reinstall_snapshot_t current = {0};
    if (check.inspection != INSPECT_COMMITTED) {
        current = *s;
        return install_retry_home(&check, target, &current, op->reservation) &&
               !memcmp(&current.accounts, &s->accounts, sizeof(s->accounts));
    }
    check.inspection = INSPECT_UNKNOWN;
    check.detail = NULL;
    install_inspect_root(&check, target, &current, op->reservation, NULL, NULL, NULL);
    return *target == TARGET_PRIVATE && check.inspection == INSPECT_COMMITTED && !check.detail &&
           check.fstab == FSTAB_VALID && !memcmp(&check.binding, &s->original, sizeof(check.binding)) &&
           !memcmp(current.previous_uuid, s->previous_uuid, 16) && !memcmp(current.home_uuid, s->home_uuid, 16) &&
           !memcmp(current.account_journal, s->account_journal, 32) &&
           !memcmp(&current.accounts, &s->accounts, sizeof(s->accounts)) &&
           !memcmp(&current.config, &s->config, sizeof(s->config));
}

install_error_t install_reinstall_execute(const install_repair_t *op, reinstall_snapshot_t *s,
    const install_reinstall_target_t *expected, const install_manifest_t *manifest,
    install_target_t *target, deploy_progress_t progress) {
    install_result_t *r = op->result;
    if (blake2b256(r->prepared.snapshot, s, sizeof(*s))) return INSTALL_METADATA;
    if (expected && memcmp(expected, &r->prepared, sizeof(*expected))) return INSTALL_CHANGED;
    bool write = expected || op->expected_recovery;
    transaction_t tx = {op, s};
    install_root_t dest = {.preserved = &s->accounts, .reservation = op->reservation,
                           .config = &s->config, .binding = s->destination,
                           .before_commit = before_commit, .published = published, .commit_context = &tx};
    memcpy(dest.home_uuid, s->home_uuid, 16);
    strcpy(dest.partuuid, r->partuuid);
    strcpy(dest.home_path, r->home_path);
    strcpy(dest.home_partuuid, r->home_partuuid);
    if (r->prepared.action == REINSTALL_FINALIZE) {
        if (write) published(&tx);
        memcpy(dest.ext2_uuid, s->root_uuid, 16);
        return finalize(&tx, s, write, manifest, &dest, target, progress);
    }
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
    r->cause.ext2 = r->prepared.action == REINSTALL_RESUME ? install_ext2_resume(r->plan, s->root_uuid, &root) :
                                        install_ext2_prepare(r->plan, &root);
    if (r->cause.ext2 != EXT2_OK) return INSTALL_EXT2_ERROR;
    install_ext2_uuid(root, s->root_uuid);
    op->stage(op->context, STAGE_PREPARE_ESP);
    esp_image_t *esp = NULL;
    r->cause.esp = install_esp_prepare_image(r->plan, serial, op->files, INSTALL_BOOT_FILES + 1, &esp);
    install_error_t error = r->cause.esp == ESP_OK ? INSTALL_OK : INSTALL_ESP_ERROR;
    if (!distinct(s)) error = INSTALL_METADATA;
    if (!error) {
        op->stage(op->context, STAGE_REVALIDATE);
        error = op->revalidate(op->context);
        if (!error && (!same_gpt(op) || !install_recovery_authorized(op))) error = INSTALL_CHANGED;
        if (!error && write && !source_matches(op, target, s)) error = INSTALL_CHANGED;
        if (!error && write) {
            int fd = op->reservation;
            if (ioctl(fd, SZPONT_BLK_REINSTALL_FORMAT, NULL)) error = INSTALL_RESERVATION;
            if (!error) error = format(op, fd, s, root, esp);
            if (!error && ioctl(fd, SZPONT_BLK_REINSTALL_DEPLOY, NULL)) error = INSTALL_RESERVATION;
        }
    }
    install_esp_release_image(esp);
    install_ext2_release(root);
    if (error || !write) return error;

    memcpy(dest.ext2_uuid, s->root_uuid, 16);
    if (install_deploy(manifest, r->root_path, &dest, true, target, progress, op->context))
        return INSTALL_DEPLOYMENT;

    if (!op->checkpoint(op->context)) return INSTALL_ENUMERATION;
    return finalize(&tx, s, true, manifest, &dest, target, progress);
}
