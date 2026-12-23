#ifndef INSTALL_BOOT_H
#define INSTALL_BOOT_H

#include "install_fat32.h"

enum { INSTALL_BOOT_FILES = 3 };
typedef struct install_boot install_boot_t;

/* The context owns the verified descriptors. Borrow or copy the three ESP
 * entries (excluding limine.conf) for use until install_boot_release(). */
install_boot_t *install_boot_load(void);
const esp_file_t *install_boot_files(const install_boot_t *boot);
void install_boot_release(install_boot_t *boot);

#endif
