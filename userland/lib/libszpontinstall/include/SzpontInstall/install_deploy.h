#ifndef INSTALL_DEPLOY_H
#define INSTALL_DEPLOY_H

#include <stdint.h>
#include <stdbool.h>
#include <SzpontAccounts/install_accounts.h>
#include <SzpontInstall/install_config.h>
#include <SzpontInstall/install_boot.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct install_manifest install_manifest_t;
typedef enum { PROFILE_CLI, PROFILE_DESKTOP } install_profile_t;
bool install_desktop_available(void);
typedef struct {
    uint64_t blocks, inodes;
} install_requirements_t;

typedef struct {
    uint8_t ext2_uuid[16];
    char partuuid[37];
    const install_account_t *account;
    const install_accounts_t *preserved;
    bool resume_copy;
    bool inspect_for_esp;
    int reservation; /* Borrowed whole-disk description for all deployment passes. */
    bool (*before_commit)(const void *context);
    void (*published)(const void *context);
    const void *commit_context;
    const install_config_t *config;
    char home_path[40], home_partuuid[37];
    uint8_t home_uuid[16];
    install_binding_t binding;
} install_root_t;

/* Owns a validated snapshot of the live manifest. Release with free(). */
install_manifest_t *install_manifest_load(install_profile_t profile);
bool install_manifest_current(const install_manifest_t *manifest, install_profile_t profile);
bool install_requirements(const install_manifest_t *manifest, bool commit, install_requirements_t *out);
bool install_capacity_ok(install_requirements_t required, uint64_t blocks, uint64_t inodes);
typedef enum { TARGET_UNOWNED, TARGET_PRIVATE, TARGET_MOUNTED, TARGET_HOME_MOUNTED } install_target_t;
/* Only in a dedicated recovery child, before any target operations. */
void install_recovery_worker_target(void);
int install_target_check(void);
int install_target_create(install_target_t *target);
int install_target_release(install_target_t *target);

/* Caller prepares a private target before disk I/O and releases it on every exit.
 * Deployment leaves it mounted only on unmount failure.
 * Caller resolves GPT identity and retains the reservation through cleanup.
 * With commit, write and verify /etc/szpontinstall.commit: regular file (no symlink),
 * UID/GID 0:0, exactly 0644, binding GPT partition IDs and full Ext2 UUIDs.
 * With szpontinstall.require_commit, PID 1 rejects a missing, unreadable or invalid
 * marker and stays in rescue. Explicit rescue and unflagged boots skip this check. */
enum deploy_phase { COPY_SYSTEM, VERIFY_SYSTEM, WRITE_COMMIT, VERIFY_COMMIT, SYNC_SYSTEM, SYNC_COMMIT };
typedef void (*deploy_progress_t)(void *context, enum deploy_phase phase, uint64_t bytes,
                                  unsigned completed, unsigned total);
int install_deploy(const install_manifest_t *manifest, const char *device, const install_root_t *root,
                   bool commit, install_target_t *target, deploy_progress_t progress, void *context);

#ifdef __cplusplus
}
#endif
#endif
