#ifndef INSTALL_DEPLOY_H
#define INSTALL_DEPLOY_H

#include <stdint.h>
#include <stdbool.h>

typedef struct install_manifest install_manifest_t;
typedef struct {
    uint64_t blocks, inodes;
} install_requirements_t;

typedef struct {
    uint8_t ext2_uuid[16];
    char partuuid[37];
} install_root_t;

/* Owns a validated snapshot of the live manifest. Release with free(). */
install_manifest_t *install_manifest_load(void);
bool install_requirements(const install_manifest_t *manifest, bool commit, install_requirements_t *out);
bool install_capacity_ok(install_requirements_t required, uint64_t blocks, uint64_t inodes);
/* Caller must release the whole-disk reservation and resolve the GPT identity first. */
int install_deploy(const install_manifest_t *manifest, const char *device, const install_root_t *root, bool commit);

#endif
