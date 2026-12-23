#ifndef INSTALL_GUI_CONTROLLER_H
#define INSTALL_GUI_CONTROLLER_H

#include "szpontinstall.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef INSTALL_GUI_LOG
#define INSTALL_GUI_LOG "/var/log/szpontinstall-gui.log"
#endif

typedef struct install_gui_controller install_gui_controller_t;
typedef struct {
    install_stage_t stage;
    unsigned done, total;
    bool final, success;
    char message[128], outcome[96];
    preview_result_t preview;
} install_gui_update_t;

/* Snapshot the enumerated view and start a read-only check. The child closes
 * client_fd (e.g. the display connection); pass -1 if none. */
install_gui_controller_t *install_gui_preflight(const install_view_t *view, install_profile_t profile,
                                                int client_fd);
/* One installation per successful preflight, with the original selection. */
bool install_gui_install(install_gui_controller_t *controller, const char *confirmation);
int install_gui_fd(const install_gui_controller_t *controller);
/* Read once on readiness. False means no complete update. A final update
 * includes the worker exit status and invalidates the event descriptor. */
bool install_gui_receive(install_gui_controller_t *controller, install_gui_update_t *update);
/* Drain outstanding events, reap and release. True only for verified install. */
bool install_gui_finish(install_gui_controller_t *controller);

#ifdef __cplusplus
}
#endif
#endif
