#include "install_fresh.h"
#include <crypt.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* Only the first sector changes between phases. The checksum covers the
 * whole alignment slot, including reserved bytes and the factory PHC hash. */
_Static_assert(sizeof(fresh_record_t) == SZPONT_REINSTALL_JOURNAL_BYTES, "fresh slot size");
_Static_assert(sizeof(((fresh_record_t *)0)->data) <= 4096, "fresh cleanup extent");
static const fresh_record_t empty;

static off_t slot(void) { return 1048576 - sizeof(fresh_record_t); }

static bool matches(int fd, const fresh_record_t *record) {
    fresh_record_t actual;
    return pread(fd, &actual, sizeof(actual), slot()) == sizeof(actual) && !memcmp(&actual, record, sizeof(actual));
}

static bool store(int fd, const fresh_record_t *record, size_t size) {
    return pwrite(fd, record, size, slot()) == (ssize_t)size && !fsync(fd) && matches(fd, record);
}

bool install_fresh_begin(fresh_record_t *j, const struct szpont_blk_fresh *pin, const char *model, uint32_t serial,
                         const install_root_t *root, const install_manifest_t *manifest) {
    memset(j, 0, sizeof(*j));
    struct szpont_fresh_header *h = &j->data.header;
    memcpy(h->magic, SZPONT_FRESH_MAGIC, 8);
    if (getentropy(h->operation, sizeof(h->operation)) || !memcmp(h->operation, (uint8_t[16]){0}, 16) ||
        !install_manifest_identity(manifest, j->data.manifest) || !install_account_valid(root->account)) return false;
    h->identity = *pin;
    j->data.binding = root->binding;
    j->data.esp_serial = serial;
    strcpy(j->data.model, model);
    j->data.config = *root->config;
    strcpy(j->data.administrator.name, root->account->name);
    strcpy(j->data.administrator.full_name, root->account->full_name);
    strcpy(j->data.administrator.hash, root->account->hash);
    return true;
}

bool install_fresh_publish(int fd, fresh_record_t *j, unsigned phase) {
    struct szpont_fresh_header *h = &j->data.header;
    if (phase != h->phase + 1 || (h->phase && !matches(fd, j))) return false;
    h->phase = phase;
    return !blake2b256(h->checksum, j->bytes + 32, sizeof(*j) - 32) &&
           store(fd, j, phase == SZPONT_FRESH_PREPARING ? sizeof(*j) : h->identity.map.sector_size);
}

install_error_t install_fresh_load(const install_repair_t *op, fresh_record_t *j,
                                   install_manifest_t **manifest, install_boot_t **boot) {
    install_result_t *r = op->result;
    install_recovery_t *c = &r->recovery;
    struct szpont_fresh_header *h = &j->data.header;
    uint8_t digest[32];
    if (pread(op->reader, j, sizeof(*j), slot()) != sizeof(*j) ||
        blake2b256(digest, j, sizeof(*j)) || memcmp(digest, c->record_digest, 32) ||
        blake2b256(digest, j->bytes + 32, sizeof(*j) - 32) || memcmp(digest, h->checksum, 32) ||
        memcmp(h->magic, SZPONT_FRESH_MAGIC, 8) || h->reserved || h->identity.map.generation ||
        h->identity.map.write_generation || !memcmp(h->operation, (uint8_t[16]){0}, 16) ||
        memcmp(j->bytes + sizeof(j->data), empty.bytes, sizeof(*j) - sizeof(j->data)) ||
        strncmp(j->data.model, c->model, sizeof(c->model)) || j->data.binding.profile > PROFILE_DESKTOP ||
        install_config_error(&j->data.config) || !install_account_valid(&j->data.administrator)) {
        c->record = RECORD_INVALID;
        return INSTALL_METADATA;
    }
    c->profile = j->data.binding.profile;
    c->profile_known = true;
    bool preparing = h->phase == SZPONT_FRESH_PREPARING;
    bool volumes_match = !memcmp(h->identity.root_uuid, c->root_uuid, 16) &&
                         !memcmp(h->identity.home_uuid, c->home_uuid, 16);
    if (preparing && !volumes_match) {
        c->state = RECOVERY_INCOMPLETE;
        return op->expected_recovery ? INSTALL_CHANGED : op->revalidate(op->context);
    }
    if (!volumes_match || (!preparing && h->phase != SZPONT_FRESH_COPYING && h->phase != SZPONT_FRESH_COMMITTING))
        return INSTALL_CHANGED;
    op->stage(op->context, STAGE_SOURCE);
    *manifest = install_manifest_load(c->profile);
    if (!install_manifest_identity(*manifest, c->manifest_digest) || memcmp(c->manifest_digest, j->data.manifest, 32))
        return INSTALL_SOURCE;
    op->stage(op->context, STAGE_BOOT_SOURCE);
    *boot = install_boot_load();
    if (!install_boot_bind(*boot, r->plan, op->metadata, c->profile, &c->binding) ||
        memcmp(&c->binding, &j->data.binding, sizeof(c->binding))) return INSTALL_BOOT_SOURCE;
    return INSTALL_OK;
}

typedef struct {
    const install_repair_t *op;
    fresh_record_t *record;
} transaction_t;

static bool seal(const void *context) {
    const transaction_t *tx = context;
    int fd = tx->op->reservation;
    return !ioctl(fd, SZPONT_BLK_FRESH_SEAL, NULL) &&
           install_fresh_publish(fd, tx->record, SZPONT_FRESH_COMMITTING);
}

static void published(const void *context) {
    const transaction_t *tx = context;
    tx->op->result->state = DISK_COMMITTED_PENDING;
}

static bool verify_esp(const install_repair_t *op, uint32_t serial) {
    install_result_t *r = op->result;
    op->stage(op->context, STAGE_VERIFY_ESP);
    r->cause.esp = install_esp_verify(op->reader, r->plan, op->files, INSTALL_BOOT_FILES + 1, &r->esp.mismatch);
    uint32_t actual;
    if (r->cause.esp == ESP_OK) {
        if (pread(op->reader, &actual, sizeof(actual), r->plan.esp_start * r->plan.sector + 67) != sizeof(actual))
            r->cause.esp = ESP_READ;
        else if (actual != serial) r->cause.esp = ESP_MISMATCH;
    }
    r->recovery.esp = r->cause.esp == ESP_OK ? CHECK_MATCH : r->cause.esp == ESP_MISMATCH ? CHECK_MISMATCH : CHECK_ERROR;
    return r->cause.esp == ESP_OK;
}

/* PREPARE pins both GPT copies, all partition identities and UUIDs. No
 * mount or Ext2 write is possible while comparing the formatter's output. */
static install_error_t finish_preparation(const install_repair_t *op, fresh_record_t *j,
                                          const install_manifest_t *manifest) {
    install_result_t *r = op->result;
    install_recovery_t *c = &r->recovery;
    layout_t p = r->plan;
    int fd = op->reservation;
    op->stage(op->context, STAGE_INSPECT);
    ext2_result_t ext = install_ext2_verify_initial(fd, p, false, c->root_uuid);
    if (ext == EXT2_OK && p.home_end) ext = install_ext2_verify_initial(fd, p, true, c->home_uuid);
    if (ext == EXT2_MISMATCH) {
        c->state = RECOVERY_INCOMPLETE;
        return op->expected_recovery ? INSTALL_CHANGED : op->revalidate(op->context);
    }
    if (ext != EXT2_OK) {
        r->cause.ext2 = ext;
        return INSTALL_EXT2_ERROR;
    }
    if (!verify_esp(op, j->data.esp_serial) && c->esp != CHECK_MISMATCH) return INSTALL_ESP_ERROR;
    c->state = RECOVERY_FRESH_PREPARING;
    c->commit = IDENTITY_MISSING;
    if (op->revalidate(op->context) || !install_recovery_authorized(op)) return INSTALL_CHANGED;
    if (!op->expected_recovery) return INSTALL_OK;
    if (c->esp == CHECK_MISMATCH) {
        install_error_t error = install_repair_fresh_esp(op, manifest, j->data.esp_serial);
        if (error) return error;
        if (!verify_esp(op, j->data.esp_serial)) return INSTALL_ESP_ERROR;
        if (!op->checkpoint(op->context)) return INSTALL_CHANGED;
    }
    op->stage(op->context, STAGE_REVALIDATE);
    uint8_t current[INSTALL_GPT_MAX];
    if (!install_manifest_current(manifest, c->profile)) return INSTALL_SOURCE;
    if (op->revalidate(op->context) || !matches(fd, j) || install_repair_read_gpt(fd, p, current) ||
        memcmp(current, op->metadata, (p.usable_start + p.total - p.usable_end) * p.sector)) return INSTALL_CHANGED;
    op->stage(op->context, STAGE_PUBLISH);
    if (ioctl(fd, SZPONT_BLK_FRESH_PUBLISH, NULL)) return INSTALL_RESERVATION;
    r->state = DISK_INCOMPLETE;
    if (!install_fresh_publish(fd, j, SZPONT_FRESH_COPYING)) return INSTALL_METADATA;
    return ioctl(fd, SZPONT_BLK_FRESH_RESUME, NULL) ? INSTALL_RESERVATION : INSTALL_OK;
}

install_error_t install_fresh_execute(const install_repair_t *op, fresh_record_t *j, const install_manifest_t *manifest,
                                      install_target_t *target, deploy_progress_t progress, bool recovering) {
    install_result_t *r = op->result;
    install_recovery_t *c = &r->recovery;
    int fd = op->reservation;
    transaction_t tx = {op, j};
    struct szpont_blk_fresh pin = j->data.header.identity;
    bool preparing = j->data.header.phase == SZPONT_FRESH_PREPARING;
    bool copying = preparing || j->data.header.phase == SZPONT_FRESH_COPYING;
    install_root_t root = {.reservation = fd, .binding = j->data.binding, .config = &j->data.config,
        .account = &j->data.administrator, .published = published, .commit_context = &tx,
        .before_commit = copying ? seal : NULL, .resume_copy = recovering && copying};
    memcpy(root.ext2_uuid, pin.root_uuid, 16);
    memcpy(root.home_uuid, pin.home_uuid, 16);
    strcpy(root.partuuid, r->partuuid);
    strcpy(root.home_partuuid, r->home_partuuid);
    strcpy(root.home_path, r->home_path);
    if (recovering) {
        pin.map.generation = c->generation;
        pin.map.write_generation = c->write_generation;
        op->stage(op->context, STAGE_RESERVE);
        if (ioctl(fd, preparing ? SZPONT_BLK_FRESH_PREPARE : SZPONT_BLK_FRESH_RECLAIM, &pin)) return INSTALL_RESERVATION;
        if (!matches(fd, j)) return INSTALL_CHANGED;
        if (install_target_create(target)) return INSTALL_TARGET;
    }
    if (recovering && preparing) {
        install_error_t error = finish_preparation(op, j, manifest);
        if (error || !op->expected_recovery) return error;
    } else if (recovering) {
        if (!verify_esp(op, j->data.esp_serial) && c->esp != CHECK_MISMATCH) return INSTALL_ESP_ERROR;
        root.inspect_for_esp = c->esp == CHECK_MISMATCH;
        c->commit = install_fresh_marker(r->root_path, &root, target, manifest);
        if (c->commit == IDENTITY_VALID && !copying) {
            if (!root.inspect_for_esp) published(&tx);
            c->state = RECOVERY_PENDING;
        } else if (c->commit == IDENTITY_MISSING) {
            c->state = copying ? RECOVERY_FRESH : RECOVERY_FRESH_COMMIT;
        } else return INSTALL_UNSAFE;

        /* Once sealed, even a missing marker can only authorize publication
         * of the already verified tree. Never re-enter the copy pass. */
        if (!copying) {
            enum deploy_phase phase = c->state == RECOVERY_PENDING ? VERIFY_COMMIT : VERIFY_SYSTEM;
            if (install_fresh_passes(manifest, r->root_path, &root, target, progress, op->context, phase, phase))
                return INSTALL_VERIFICATION;
            c->manifest = FILES_MATCH;
        }
        if (root.inspect_for_esp) c->state = RECOVERY_FRESH_ESP;
        if (op->revalidate(op->context) || !install_recovery_authorized(op)) return INSTALL_CHANGED;
        if (!op->expected_recovery) return INSTALL_OK;
        if (root.inspect_for_esp) {
            install_error_t error = install_repair_fresh_esp(op, manifest, j->data.esp_serial);
            if (error) return error;
            if (!verify_esp(op, j->data.esp_serial)) return INSTALL_ESP_ERROR;
            /* Never use the pre-repair decision to advance or clear the slot. */
            return matches(op->reader, j) ? INSTALL_OK : INSTALL_CHANGED;
        }
        if (copying && ioctl(fd, SZPONT_BLK_FRESH_RESUME, NULL)) return INSTALL_RESERVATION;
    }
    if (!recovering || c->state != RECOVERY_PENDING) {
        r->state = DISK_INCOMPLETE;
        if (install_fresh_passes(manifest, r->root_path, &root, target, progress, op->context,
                                 copying ? COPY_SYSTEM : WRITE_COMMIT, VERIFY_COMMIT)) return INSTALL_DEPLOYMENT;
    }
    if (!verify_esp(op, j->data.esp_serial)) return INSTALL_ESP_ERROR;
    op->stage(op->context, STAGE_CLEAR_RECOVERY);
    if (!matches(op->reader, j) || ioctl(fd, SZPONT_BLK_FRESH_CLEANUP, NULL) || !store(fd, &empty, 4096))
        return INSTALL_CLEANUP;
    return INSTALL_OK;
}
