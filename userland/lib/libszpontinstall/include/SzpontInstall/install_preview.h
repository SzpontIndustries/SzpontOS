#ifndef INSTALL_PREVIEW_H
#define INSTALL_PREVIEW_H

#ifdef __cplusplus
extern "C" {
#endif
#include <SzpontInstall/install_engine.h>

typedef enum { GUI_FRESH, GUI_REPAIR, GUI_REINSTALL, GUI_RECOVER } install_gui_mode_t;

/* The inventory owns all device pointers, including the current selection. */
typedef struct {
    device_t *devices;
    int count;
    const device_t *selected;
    bool desktop;
    bool replace_partitions;
    layout_options_t layout;
    const install_config_t *config;
    install_gui_mode_t mode;
} install_view_t;

/* Pointer-free so a worker may send the result to a UI process. */
typedef struct {
    char status[160], layout[112], ranges[160];
    install_refusal_t refusal;
    char advice[96], command[80];
    bool stale;
} preview_result_t;

void install_refresh(install_view_t *view, void (*warning)(const char *));
const device_t *install_disk_at(const install_view_t *view, int index);
const char *install_capacity(uint64_t sectors, char out[32]);
const char *install_profile_label(install_profile_t profile);
preview_result_t install_preview_result(const install_result_t *result);
preview_result_t install_preview(const install_view_t *view, install_profile_t profile);
#ifdef __cplusplus
}
#endif
#endif
