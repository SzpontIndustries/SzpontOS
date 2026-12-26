#ifndef INSTALL_BOOT_H
#define INSTALL_BOOT_H

#include <SzpontInstall/install_fat32.h>
#include <SzpontInstall/install_runtime.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { INSTALL_BOOT_FILES = 3 };
typedef struct {
    uint8_t version[8], assets[INSTALL_BOOT_FILES][32], gpt[32], profile, checksum[32];
} install_binding_t;
#define INSTALL_BINDING_PATH "etc/szpontinstall.boot"
#define INSTALL_RUNTIME_PENDING "etc/.szpont-runtime"
/* Keep the original boot binding intact in the alignment-slot protocols. */
typedef struct {
    install_binding_t boot;
    uint8_t version[8], manifest[32];
    uint32_t crc[7]; /* init, login, sh, libc, libm, accounts, installer */
    uint8_t checksum[32];
} install_source_t;
typedef struct {
    install_source_t source;
    desktop_crc_t desktop;
    uint8_t checksum[32];
} install_desktop_source_t;
/* Prefix the envelope so a truncated record cannot become a legacy binding. */
typedef struct {
    uint8_t version[8];
    install_desktop_source_t runtime;
    uint8_t root[16], home[16];
    runtime_settings_t generated;
    uint8_t loader_digest[32];
    uint8_t checksum[32];
} install_runtime_source_t;
typedef struct install_boot install_boot_t;

/* The context owns the verified descriptors. Borrow or copy the three ESP
 * entries (excluding limine.conf) for use until install_boot_release(). */
install_boot_t *install_boot_load(void);
bool install_boot_bind(const install_boot_t *boot, layout_t plan, const uint8_t *metadata,
                       unsigned profile, install_binding_t *binding);
const esp_file_t *install_boot_files(const install_boot_t *boot);
void install_boot_release(install_boot_t *boot);

#ifdef __cplusplus
}
#endif
#endif
