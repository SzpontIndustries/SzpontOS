#ifndef INSTALL_CONFIG_H
#define INSTALL_CONFIG_H
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char language[24], keyboard[8], timezone[48], hostname[64];
} install_config_t;

install_config_t install_config_defaults(void);
const char *install_config_error(const install_config_t *config);
extern const char *const install_languages[];
extern const char *const install_keyboards[];
extern const char *const install_timezones[];

#ifdef __cplusplus
}
#endif
#endif
