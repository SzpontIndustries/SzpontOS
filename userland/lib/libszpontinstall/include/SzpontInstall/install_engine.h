#ifndef INSTALL_ENGINE_H
#define INSTALL_ENGINE_H

#include <SzpontInstall/install_deploy.h>
#include <SzpontInstall/install_ext2.h>
#include <SzpontInstall/install_fat32.h>
#include <SzpontInstall/install_gpt_io.h>
#include <SzpontInstall/install_inventory.h>
#include <SzpontInstall/install_identity_status.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    INSTALL_VERIFY_SOURCE = 1, INSTALL_PLAN, INSTALL_PREFLIGHT, INSTALL_INSPECT, INSTALL_VERIFY,
    INSTALL_VERIFY_ESP, INSTALL_VERIFY_ALL, INSTALL_WRITE_GPT, INSTALL_PREPARE, INSTALL_DEPLOY, INSTALL_UEFI,
    INSTALL_REPAIR_CHECK, INSTALL_REPAIR_BOOT, INSTALL_REINSTALL_CHECK, INSTALL_REINSTALL_KEEP_HOME,
    INSTALL_RECOVER_CHECK, INSTALL_RECOVER_APPLY
} install_mode_t;

typedef enum { RECOVER_NONE, RECOVER_ESP = 1, RECOVER_RESUME = 2, RECOVER_CLEANUP = 4, RECOVER_RUNTIME = 8 } install_operation_t;
typedef struct install_recovery install_recovery_t;

typedef enum { REINSTALL_FRESH, REINSTALL_RESUME, REINSTALL_FINALIZE } reinstall_action_t;

typedef struct {
    char disk[40], root[40], home[40], home_partuuid[37];
    uint64_t generation, write_generation;
    install_binding_t binding;
    uint8_t snapshot[32];
    char accounts[KEEP_USERS * 60];
    reinstall_action_t action;
    bool pending_accounts;
} install_reinstall_target_t;

typedef struct {
    install_mode_t mode;
    const char *disk;          /* /dev/<whole disk>, absent for source verification */
    const char *confirm_erase; /* exact disk path, required only for destructive modes */
    void (*inventory_warning)(const char *path); /* optional; NULL path for invalid name */
    install_profile_t profile; /* zero-initialized requests select CLI */
    /* Explicit whole-disk replacement, only with a pinned inventory and
     * PREFLIGHT/UEFI. Ordinary installs require a disk without partitions. */
    bool replace_partitions;
    const install_account_t *account; /* required for deployment, borrowed during the run */
    const install_config_t *config; /* NULL selects the system defaults */
    layout_options_t layout;
    const char *confirm_repair; /* exact disk path, with pinned inventory */
    const install_binding_t *expected_binding;
    const char *confirm_reinstall;
    const install_reinstall_target_t *expected_reinstall;
    const install_recovery_t *expected_recovery;
    const char *confirm_recovery;
    install_operation_t operation;
} install_request_t;

typedef enum {
    STAGE_REQUEST, STAGE_PLAN, STAGE_TARGET, STAGE_SOURCE, STAGE_BOOT_SOURCE,
    STAGE_MOUNTPOINT, STAGE_RESERVE, STAGE_REVALIDATE, STAGE_PREFLIGHT,
    STAGE_GPT, STAGE_FAT32, STAGE_EXT2, STAGE_ESP, STAGE_PUBLISH, STAGE_CLOSE,
    STAGE_RESOLVE, STAGE_COPY, STAGE_VERIFY, STAGE_COMMIT, STAGE_VERIFY_COMMIT,
    STAGE_CLEANUP, STAGE_INSPECT, STAGE_VERIFY_ESP, STAGE_SYNC_SYSTEM, STAGE_SYNC_COMMIT,
    STAGE_PREPARE_ESP, STAGE_SYNC_ESP, STAGE_CLEAR_RECOVERY
} install_stage_t;

typedef enum {
    DISK_UNCHANGED, DISK_INCOMPLETE, DISK_GPT_VERIFIED, DISK_PREPARED,
    DISK_DEPLOYED, DISK_INSTALL_VERIFIED, DISK_REPAIRED, DISK_COMMITTED_PENDING,
    DISK_RUNTIME_PENDING, DISK_FRESH_PENDING
} install_state_t;

/* Evidence from the existing disk, independent of this run's write state. */
typedef enum {
    INSPECT_UNKNOWN, INSPECT_UNRECOGNIZED, INSPECT_OTHER_LAYOUT, INSPECT_COMMITTED,
    INSPECT_NO_COMMIT, INSPECT_INVALID_COMMIT, INSPECT_INVALID_FSTAB, INSPECT_INVALID_ETC
} install_inspection_t;

typedef enum { FSTAB_UNCHECKED, FSTAB_VALID, FSTAB_MISSING, FSTAB_INVALID } install_fstab_t;
typedef enum { FILES_UNCHECKED, FILES_MATCH, FILES_FAILED, FILES_IO } install_files_t;

/* PREPARE can succeed on disk even if the kernel cannot publish the nodes. */
typedef enum {
    PUBLICATION_NONE, PUBLICATION_READY, PUBLICATION_EXISTING, PUBLICATION_FAILED,
    PUBLICATION_UNREADABLE, PUBLICATION_MISMATCH
} install_publication_t;

typedef enum {
    INSTALL_OK, INSTALL_INVALID_REQUEST, INSTALL_PERMISSION, INSTALL_ENUMERATION,
    INSTALL_NOT_FOUND, INSTALL_UNSAFE, INSTALL_EXISTING_NODES, INSTALL_TARGET,
    INSTALL_SOURCE, INSTALL_BOOT_SOURCE, INSTALL_OPEN, INSTALL_RESERVATION,
    INSTALL_CHANGED, INSTALL_CAPACITY, INSTALL_METADATA, INSTALL_GPT_IO,
    INSTALL_FAT32_ERROR, INSTALL_EXT2_ERROR, INSTALL_ESP_ERROR, INSTALL_PUBLICATION,
    INSTALL_CLOSE, INSTALL_ROOT, INSTALL_DEPLOYMENT, INSTALL_CLEANUP, INSTALL_VERIFICATION
} install_error_t;

typedef enum {
    REFUSAL_NONE, REFUSAL_PARTITIONS, REFUSAL_MOUNTED, REFUSAL_MOUNT_UNKNOWN, REFUSAL_MOUNTPOINT
} install_refusal_t;

/* Shared inventory/layout refusals leave both checks NOT_RUN. MATCH covers
 * only the requested scope (--inspect does not compare the manifest). */
typedef enum { CHECK_NOT_RUN, CHECK_MATCH, CHECK_MISMATCH, CHECK_ERROR } install_check_t;

typedef enum {
    RECOVERY_UNKNOWN, RECOVERY_UNCHANGED, RECOVERY_INCOMPLETE, RECOVERY_VERIFIED,
    RECOVERY_PENDING, RECOVERY_REPAIRABLE, RECOVERY_RESUMABLE, RECOVERY_FRESH, RECOVERY_FRESH_COMMIT,
    RECOVERY_RUNTIME, RECOVERY_REINSTALL_ESP, RECOVERY_ESP_THEN_RUNTIME, RECOVERY_FRESH_ESP,
    RECOVERY_FRESH_PREPARING
} install_recovery_state_t;
typedef enum { RECORD_UNCHECKED, RECORD_EMPTY, RECORD_INVALID, RECORD_KEEP, RECORD_DONE, RECORD_FRESH } install_record_t;

typedef struct {
    bool pending, legacy, interrupted_mount;
    uint8_t source_digest[32];
    unsigned count;
    /* Manifest indices below 32768, generated Xorg outputs above them. */
    uint16_t entries[RUNTIME_MANIFEST_MAX + RUNTIME_XORG_COUNT + 1];
    install_config_t regional;
} install_runtime_plan_t;

struct install_recovery {
    char disk[40], model[41], esp_id[37], root_id[37], home_id[37];
    uint64_t generation, write_generation, sector, size;
    uint8_t disk_guid[16], root_uuid[16], home_uuid[16], record_digest[32], manifest_digest[32];
    install_binding_t binding;
    install_profile_t profile;
    bool profile_known;
    install_check_t esp;
    install_files_t manifest;
    identity_status_t commit;
    install_record_t record;
    install_recovery_state_t state;
    unsigned allowed;
    install_runtime_plan_t runtime;
};

/* Resolve compact IPC indices against the inspected ISO. Release with free(). */
typedef char install_runtime_path_t[258];
install_runtime_path_t *install_runtime_paths(const install_recovery_t *recovery);

typedef struct {
    install_check_t status;
    install_stage_t stage;
    install_error_t error;
    const char *detail;
} install_check_result_t;

typedef struct {
    install_check_result_t check;
    esp_result_t cause;
    const char *mismatch; /* static path, NULL for FAT32 metadata */
} install_esp_result_t;

typedef struct {
    install_check_result_t check;
    install_inspection_t inspection;
    identity_status_t commit;
    install_fstab_t fstab;
    install_files_t files;
} install_root_result_t;

typedef struct {
    install_stage_t stage; /* last stage on success, failing stage otherwise */
    install_state_t state;
    enum { CLEANUP_NOT_NEEDED, CLEANUP_OK, CLEANUP_FAILED } cleanup;
    install_esp_result_t esp;
    install_root_result_t root;
    /* Aggregate fields for the existing single-component CLI. */
    install_inspection_t inspection;
    install_fstab_t fstab;
    install_files_t files;
    install_error_t error;
    install_publication_t publication;
    install_refusal_t refusal;
    char checked_disk[40]; /* Whole disk matched in the initial inventory, never a child. */
    const char *detail; /* optional static diagnostic */
    char inventory_path[40]; /* offending disk or partition, empty if unknown */
    const char *esp_mismatch; /* static file path, NULL for metadata mismatch */
    union {
        gpt_io_result_t gpt;
        fat32_result_t fat32;
        ext2_result_t ext2;
        esp_result_t esp;
    } cause;
    layout_t plan;
    const char *table;
    install_requirements_t requirements;
    ext2_geometry_t geometry;
    uint64_t available_blocks;
    char root_path[40], partuuid[37];
    char home_path[40], home_partuuid[37];
    char root_conflict_path[40]; /* lexicographically first other match */
    unsigned root_extra_matches; /* beyond the two reported paths */
    bool repairing;
    bool reinstalling;
    install_reinstall_target_t prepared;
    install_binding_t binding;
    install_recovery_t recovery;
} install_result_t;

/* Read-only mount of a resolved root. NULL manifest requests metadata only. */
struct reinstall_snapshot;
void install_inspect_root(install_result_t *result, install_target_t *target, struct reinstall_snapshot *snapshot,
                          int reservation, const install_manifest_t *manifest, deploy_progress_t progress, void *context);

/* Synchronous, borrowed snapshot. Each visited stage starts at completed=0;
 * copy and verification also report entry counts. The return value is final
 * after cleanup, even when no observer is supplied. */
typedef void (*install_progress_t)(void *context, const install_result_t *snapshot,
                                   uint64_t bytes, unsigned completed, unsigned total);
install_result_t install_run(const install_request_t *request, install_progress_t progress, void *context);
/* Pin the sorted selection snapshot through the final pre-GPT scan. */
install_result_t install_run_checked(const install_request_t *request, install_progress_t progress, void *context,
                                     const device_t *inventory, int count);

install_operation_t install_recovery_operation(install_recovery_state_t state);

#ifdef __cplusplus
}
#endif
#endif
