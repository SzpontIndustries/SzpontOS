#define _POSIX_C_SOURCE 200809L
#include "install_recovery.h"
#include <fcntl.h>
#include <linux/szpont_block.h>
#include <string.h>
#include <unistd.h>

void install_recovery_disk(install_recovery_t *c, const device_t *disk, const char *path) {
    strcpy(c->disk, path);
    strcpy(c->model, disk->model);
    c->generation = disk->generation;
    c->write_generation = disk->write_generation;
    c->sector = disk->sector;
    c->size = disk->size;
}

/* An unrecognized partition table alone does not establish a fresh target.
 * Look for residual GPT, alignment-slot or filesystem metadata at both ends.
 * This diagnosis never authorizes erasure. */
install_error_t install_recovery_blank(install_recovery_t *c) {
    if (c->size < 4096 || c->size > INT64_MAX / 512) return INSTALL_UNSAFE;
    int fd = open(c->disk, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return INSTALL_OPEN;
    uint8_t data[16384];
    static const uint8_t zero[sizeof(data)];
    install_error_t error = INSTALL_OK;
    for (unsigned i = 0; i < 128; ++i) {
        off_t at = i < 64 ? i * sizeof(data) : c->size * 512 - (128 - i) * sizeof(data);
        if (pread(fd, data, sizeof(data), at) != sizeof(data)) error = INSTALL_METADATA;
        else if (memcmp(data, zero, sizeof(data))) error = INSTALL_UNSAFE;
        if (error) break;
    }
    if (close(fd)) return INSTALL_CLOSE;
    if (!error) c->state = RECOVERY_UNCHANGED;
    return error;
}

static bool volumes(const install_repair_t *op, uint8_t root[16], uint8_t home[16], bool *blank) {
    layout_t p = op->result->plan;
    uint8_t block[4096];
    static const uint8_t zero[sizeof(block)];
    if (pread(op->reader, block, sizeof(block), p.root_start * p.sector) != sizeof(block)) return false;
    *blank = !memcmp(block, zero, sizeof(block));
    memcpy(root, block + 1128, 16);
    return !p.home_end || pread(op->reader, home, 16, p.root_end * p.sector + 1128) == 16;
}

install_error_t install_recovery_probe(const install_repair_t *op, bool *unformatted) {
    install_result_t *r = op->result;
    install_recovery_t *c = &r->recovery;
    memcpy(c->disk_guid, op->metadata + r->plan.sector + 56, 16);
    strcpy(c->esp_id, op->esp->partuuid);
    strcpy(c->root_id, r->partuuid);
    strcpy(c->home_id, r->home_partuuid);
    c->record = install_reinstall_probe(op, c->record_digest);
    if (c->record == RECORD_UNCHECKED || !volumes(op, c->root_uuid, c->home_uuid, unformatted))
        return INSTALL_METADATA;
    return INSTALL_OK;
}

static bool same_volumes(const install_repair_t *op) {
    const install_recovery_t *c = &op->result->recovery;
    uint8_t root[16], home[16] = {0}, digest[32];
    bool blank;
    return volumes(op, root, home, &blank) && !blank && !memcmp(root, c->root_uuid, 16) &&
           !memcmp(home, c->home_uuid, 16) && install_reinstall_probe(op, digest) != RECORD_UNCHECKED &&
           !memcmp(digest, c->record_digest, 32);
}

install_operation_t install_recovery_operation(install_recovery_state_t state) {
    switch (state) {
    case RECOVERY_PENDING: return RECOVER_CLEANUP;
    case RECOVERY_FRESH:
    case RECOVERY_FRESH_COMMIT:
    case RECOVERY_RESUMABLE: return RECOVER_RESUME;
    case RECOVERY_FRESH_ESP:
    case RECOVERY_ESP_THEN_RUNTIME:
    case RECOVERY_REINSTALL_ESP:
    case RECOVERY_REPAIRABLE: return RECOVER_ESP;
    case RECOVERY_FRESH_PREPARING: return RECOVER_RESUME;
    case RECOVERY_RUNTIME: return RECOVER_RUNTIME;
    default: return RECOVER_NONE;
    }
}

static bool same_runtime(const install_runtime_plan_t *a, const install_runtime_plan_t *b) {
    return a->pending == b->pending && a->legacy == b->legacy && a->interrupted_mount == b->interrupted_mount &&
           !memcmp(a->source_digest, b->source_digest, sizeof(a->source_digest)) &&
           a->count == b->count && a->count <= RUNTIME_COUNT(a->entries) &&
           !memcmp(a->entries, b->entries, a->count * sizeof(*a->entries)) &&
           !memcmp(&a->regional, &b->regional, sizeof(a->regional));
}

static bool same(const install_recovery_t *a, const install_recovery_t *b) {
    return a->generation == b->generation && a->write_generation == b->write_generation &&
           a->sector == b->sector && a->size == b->size && a->profile == b->profile &&
           a->profile_known == b->profile_known && a->state == b->state &&
           install_recovery_operation(a->state) == b->allowed &&
           a->esp == b->esp && a->manifest == b->manifest && a->commit == b->commit && a->record == b->record &&
           !strncmp(a->disk, b->disk, sizeof(a->disk)) && !strncmp(a->model, b->model, sizeof(a->model)) &&
           !memcmp(a->disk_guid, b->disk_guid, 16) && !memcmp(a->esp_id, b->esp_id, 37) &&
           !memcmp(a->root_id, b->root_id, 37) && !memcmp(a->home_id, b->home_id, 37) &&
           !memcmp(a->root_uuid, b->root_uuid, 16) && !memcmp(a->home_uuid, b->home_uuid, 16) &&
           !memcmp(a->record_digest, b->record_digest, 32) && !memcmp(a->manifest_digest, b->manifest_digest, 32) &&
           same_runtime(&a->runtime, &b->runtime) &&
           !memcmp(&a->binding, &b->binding, sizeof(a->binding));
}

bool install_recovery_authorized(const install_repair_t *op) {
    return !op->expected_recovery || (same(&op->result->recovery, op->expected_recovery) && same_volumes(op));
}

install_error_t install_recovery_check(const install_repair_t *op, const install_manifest_t *manifest,
                                       const reinstall_snapshot_t *snapshot, install_target_t *target,
                                       deploy_progress_t progress, install_operation_t operation) {
    install_result_t *r = op->result;
    install_recovery_t *c = &r->recovery;
    c->binding = snapshot ? snapshot->destination : r->binding;
    c->profile = c->binding.profile;
    c->profile_known = true;
    if (!install_manifest_identity(manifest, c->manifest_digest)) return INSTALL_SOURCE;
    op->stage(op->context, STAGE_VERIFY_ESP);
    r->esp.cause = install_esp_verify(op->reader, r->plan, op->files, INSTALL_BOOT_FILES + 1, &r->esp.mismatch);
    c->esp = r->esp.cause == ESP_OK ? CHECK_MATCH : r->esp.cause == ESP_MISMATCH ? CHECK_MISMATCH : CHECK_ERROR;
    r->esp.check = (install_check_result_t){.status = c->esp, .stage = STAGE_VERIFY_ESP,
        .error = c->esp == CHECK_MATCH ? INSTALL_OK : INSTALL_ESP_ERROR};
    r->cause.esp = r->esp.cause;
    if (c->esp == CHECK_ERROR) return INSTALL_ESP_ERROR;
    if (snapshot) {
        if (r->prepared.action == REINSTALL_FRESH) return INSTALL_UNSAFE;
        if (r->prepared.action == REINSTALL_FINALIZE) {
            if ((c->record != RECORD_KEEP && c->record != RECORD_DONE) || c->commit != IDENTITY_VALID)
                return INSTALL_UNSAFE;
            /* Provisional until finalize() verifies the mounted destination
             * and repeats the ESP comparison under the same reservation. */
            c->state = c->esp == CHECK_MISMATCH ? RECOVERY_REINSTALL_ESP : RECOVERY_PENDING;
        } else {
            c->state = RECOVERY_RESUMABLE;
        }
    } else {
        install_binding_t binding = r->binding;
        r->inspection = INSPECT_UNKNOWN;
        r->files = FILES_UNCHECKED;
        install_inspect_root(r, target, NULL, op->reservation, manifest, progress, op->context);
        c->manifest = r->files;
        if (*target != TARGET_PRIVATE) return INSTALL_CLEANUP;
        if (c->record != RECORD_EMPTY || c->commit != IDENTITY_VALID || r->root.commit != IDENTITY_VALID ||
            r->inspection != INSPECT_COMMITTED || r->fstab != FSTAB_VALID || r->detail || c->manifest != FILES_MATCH ||
            memcmp(&binding, &r->binding, sizeof(binding))) return INSTALL_VERIFICATION;
        /* Power loss can also occur between writable mount and mkdir, or
         * between removing the barrier and the clean unmount. Recognize
         * only our Ext2 replay tag, never an unrelated dirty filesystem. */
        uint8_t sb[200];
        if (pread(op->reader, sb, sizeof(sb), r->plan.root_start * r->plan.sector + 1024) != sizeof(sb) ||
            memcmp(sb + 104, c->root_uuid, 16)) return INSTALL_METADATA;
        if (sb[58] != 1 || sb[59]) {
            uint8_t tag[64] = SZPONT_RUNTIME_MAGIC;
            memcpy(tag + 8, c->root_uuid, 16);
            if (sb[58] || sb[59] || memcmp(sb + 136, tag, sizeof(tag))) return INSTALL_UNSAFE;
            c->runtime.interrupted_mount = true;
        }
        c->state = c->esp == CHECK_MATCH ? RECOVERY_VERIFIED : RECOVERY_REPAIRABLE;
        if (c->runtime.count || c->runtime.pending || c->runtime.interrupted_mount) {
            if (install_config_error(&c->runtime.regional) ||
                (c->runtime.legacy && !install_runtime_legacy(manifest, &c->runtime, &op->files[2]))) {
                r->detail = "Cannot independently confirm runtime repair source";
                return INSTALL_UNSAFE;
            }
            if (c->runtime.count) c->manifest = r->files = FILES_FAILED;
            c->state = c->esp == CHECK_MISMATCH ? RECOVERY_ESP_THEN_RUNTIME : RECOVERY_RUNTIME;
        }
    }
    if (op->expected_recovery && install_recovery_operation(c->state) != operation) return INSTALL_CHANGED;
    return INSTALL_OK;
}
