#ifndef INSTALL_DEPLOY_H
#define INSTALL_DEPLOY_H

#include <stdint.h>

typedef struct install_manifest install_manifest_t;

/* Owns a validated snapshot of the live manifest. Release with free(). */
install_manifest_t *install_manifest_load(void);
/* Caller must release the whole-disk reservation and resolve the GPT identity first. */
int install_deploy(const install_manifest_t *manifest, const char *device, const uint8_t uuid[16]);

#endif
