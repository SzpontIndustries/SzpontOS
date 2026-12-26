#ifndef INSTALL_GUI_CONTROLLER_H
#define INSTALL_GUI_CONTROLLER_H

#include <libszpontinstall/szpontinstall.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Presentation only. The controller retains the original checked snapshot. */
typedef struct {
    const char *state, *action, *effects;
    char checks[144], transaction[112];
} install_gui_recovery_view_t;
install_gui_recovery_view_t install_gui_describe(const install_recovery_t *snapshot);
bool install_gui_filter(const void *native_event, unsigned long window, const char *path);

#ifndef INSTALL_GUI_LOG
#define INSTALL_GUI_LOG "/var/log/szpontinstall-gui.log"
#endif

typedef struct install_gui_controller install_gui_controller_t;
typedef struct {
    install_stage_t stage;
    unsigned done, total;
    bool final, success;
    bool committed_pending;
    bool reinspect;
    /* Confirmed pre-write refusal only. Finish and start a fresh preflight. */
    bool safe_to_reselect;
    char message[128], outcome[96];
    preview_result_t preview;
    layout_t plan;
    char root_path[40], partuuid[37];
    install_binding_t binding;
    union {
        install_reinstall_target_t prepared;
        install_recovery_t recovery;
    };
} install_gui_update_t;

/* Snapshot the enumerated view and start a read-only check. The child closes
 * client_fd (e.g. the display connection); pass -1 if none. The caller owns
 * each non-NULL result until finish(), even after a final update. Both start
 * functions optionally return a static log startup error via error. */
install_gui_controller_t *install_gui_preflight(const install_view_t *view, install_profile_t profile,
                                                int client_fd, const char **error);
bool install_gui_account(install_gui_controller_t *controller, const install_account_t *account);
/* Calls during preflight return false without interrupting it. After a successful
 * final preflight update, the first call consumes that result even for NULL, an
 * inexact path or worker startup failure. On success watch the new fd. On
 * rejection or cancellation, finish and retry with a new controller. */
bool install_gui_install(install_gui_controller_t *controller, const char *confirmation, const char **error);
int install_gui_fd(const install_gui_controller_t *controller);
/* Borrowed until controller teardown; one path per approved replacement. */
const char *install_gui_runtime_path(const install_gui_controller_t *controller, unsigned index);
/* Read once on readiness. False means no complete update. A full pipe drops
 * whole intermediate updates without delaying installation or logging. After
 * closing the log the worker waits briefly for space for the final frame.
 * A missing frame yields "Worker lost", never success. The final update also
 * checks the worker exit status and invalidates the event descriptor. */
bool install_gui_receive(install_gui_controller_t *controller, install_gui_update_t *update);
/* GUI variant: after the pipe closes, unwatch it and retry on timer ticks
 * until the child has exited and the final result is available. */
bool install_gui_receive_async(install_gui_controller_t *controller, install_gui_update_t *update);
/* Unwatch the fd first. Call once to drain events, wait for any running worker
 * (without cancelling installation) and free the snapshot and controller.
 * Clear the caller's pointer. True only for verified install; NULL is safe. */
bool install_gui_finish(install_gui_controller_t *controller);

#ifdef __cplusplus
}
#endif
#endif
