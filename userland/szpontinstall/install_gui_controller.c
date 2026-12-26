#define _POSIX_C_SOURCE 200809L
#include "install_gui_controller.h"
#include "install_gui_log.h"
#include <libszpontinstall/install_recovery.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct install_gui_controller {
    device_t *inventory;
    install_runtime_path_t *paths;
    int count, client_fd, fd;
    install_profile_t profile;
    layout_options_t layout;
    install_account_t account;
    install_config_t config;
    install_gui_mode_t mode;
    union {
        install_reinstall_target_t prepared;
        install_recovery_t recovery;
    };
    install_binding_t binding;
    char path[40];
    pid_t child;
    size_t used;
    install_gui_update_t next;
    bool replace_partitions, writing, passed, log_close_failed, awaiting_exit, received_final;
};

typedef struct {
    progress_view_t view;
    const char *path;
    int fd;
    gui_log_t log;
} worker_t;

_Static_assert(sizeof(install_gui_update_t) <= PIPE_BUF,
               "GUI updates must fit in one atomic pipe write");

enum { INSTALL_GUI_FINAL_WAIT_MS = 1000 };

static void publish(worker_t *w, const install_gui_update_t *u) {
    if (w->fd < 0) return;
    int64_t start = u->final ? install_monotonic_ms() : -1;
    bool writable = false;
    for (;;) {
        ssize_t n = write(w->fd, u, sizeof(*u));
        if (n == (ssize_t)sizeof(*u)) return;
        if (n >= 0 || (errno != EINTR && errno != EAGAIN)) break;
        if (!u->final) {
            if (errno == EINTR) continue;
            return; /* Drop this progress update only. */
        }
        bool interrupted = errno == EINTR;
        int64_t now = install_monotonic_ms();
        if (start < 0 || now < start || now - start >= INSTALL_GUI_FINAL_WAIT_MS) break;
        if (interrupted) continue;
        int remaining = INSTALL_GUI_FINAL_WAIT_MS - (int)(now - start);
        /* SzpontOS may report POLLOUT for less than a frame of free space. */
        if (writable) {
            struct timespec delay = {.tv_nsec = (remaining < 10 ? remaining : 10) * 1000000L};
            if (nanosleep(&delay, NULL) < 0 && errno != EINTR) break;
        } else {
            struct pollfd pfd = {.fd = w->fd, .events = POLLOUT};
            int ready = poll(&pfd, 1, remaining);
            if (ready < 0) {
                if (errno != EINTR) break;
            } else if (!ready || !(pfd.revents & POLLOUT)) break;
            else writable = true;
        }
        now = install_monotonic_ms();
        if (now < start || now - start >= INSTALL_GUI_FINAL_WAIT_MS) break;
    }
    close(w->fd);
    w->fd = -1;
}

static void progress(void *context, const install_result_t *r, uint64_t bytes, unsigned done, unsigned total) {
    (void)bytes;
    worker_t *w = context;
    if (r->stage != STAGE_COPY && r->stage != STAGE_VERIFY) total = 0;
    if (!install_progress_due(&w->view, r->stage, done, total)) return;
    install_gui_update_t u = {.stage = r->stage, .done = done, .total = total};
    snprintf(u.message, sizeof(u.message), "%s", install_stage_name(r->stage));
    if (total) snprintf(u.outcome, sizeof(u.outcome), "%u/%u manifest entries", done, total);
    gui_log_write(&w->log, w->path, &u);
    publish(w, &u);
}

static void worker(const install_gui_controller_t *c, int fd, const char *confirmation, FILE *log) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    if (c->client_fd >= 0) close(c->client_fd);
    worker_t w = {.path = c->path, .fd = fd, .log.stream = log};
    install_gui_update_t u = {.final = true};
    install_request_t request = {.mode = confirmation ? INSTALL_UEFI : INSTALL_PREFLIGHT,
        .layout = c->layout, .config = &c->config, .disk = c->path, .confirm_erase = confirmation, .profile = c->profile,
        .replace_partitions = c->replace_partitions, .account = confirmation ? &c->account : NULL};
    bool repair = c->mode == GUI_REPAIR;
    bool reinstall = c->mode == GUI_REINSTALL;
    bool recover = c->mode == GUI_RECOVER;
    if (recover) {
        install_recovery_worker_target();
        request = (install_request_t){.mode = confirmation ? INSTALL_RECOVER_APPLY : INSTALL_RECOVER_CHECK,
            .disk = c->path, .confirm_recovery = confirmation, .expected_recovery = confirmation ? &c->recovery : NULL,
            .operation = confirmation ? c->recovery.allowed : RECOVER_NONE};
    } else if (reinstall) {
        request = (install_request_t){.mode = confirmation ? INSTALL_REINSTALL_KEEP_HOME : INSTALL_REINSTALL_CHECK,
            .disk = c->path, .confirm_reinstall = confirmation, .expected_reinstall = confirmation ? &c->prepared : NULL};
    } else if (repair) {
        request = (install_request_t){.mode = confirmation ? INSTALL_REPAIR_BOOT : INSTALL_REPAIR_CHECK,
            .disk = c->path, .confirm_repair = confirmation, .expected_binding = confirmation ? &c->binding : NULL};
    }
    install_result_t r = install_run_checked(&request, progress, &w, c->inventory, c->count);
    u.stage = r.stage;
    u.committed_pending = r.state == DISK_COMMITTED_PENDING;
    u.plan = r.plan;
    bool matched = !strcmp(r.checked_disk, c->path);
    bool esp_only = repair || request.operation == RECOVER_ESP;
    bool inspecting = request.mode == INSTALL_RECOVER_CHECK;
    bool pending = inspecting && u.committed_pending && r.recovery.state == RECOVERY_PENDING;
    bool repaired_pending = request.operation == RECOVER_ESP && u.committed_pending &&
                            r.recovery.state == RECOVERY_REINSTALL_ESP;
    bool runtime_pending = request.operation == RECOVER_ESP && r.state == DISK_RUNTIME_PENDING &&
                           r.recovery.state == RECOVERY_ESP_THEN_RUNTIME;
    bool fresh_pending = request.operation == RECOVER_ESP && r.state == DISK_FRESH_PENDING &&
                         r.recovery.state == RECOVERY_FRESH_ESP;
    u.success = r.error == INSTALL_OK && r.cleanup != CLEANUP_FAILED &&
        (confirmation ? fresh_pending || runtime_pending || repaired_pending ||
                        r.state == (esp_only ? DISK_REPAIRED : DISK_INSTALL_VERIFIED) :
         (r.state == DISK_UNCHANGED || pending) && !r.refusal && matched);
    if (recover) {
        u.recovery = r.recovery;
        if (strcmp(r.recovery.disk, c->path)) u.success = false;
        if (!u.success || !inspecting) u.recovery.allowed = RECOVER_NONE;
    }
    if (u.success) {
        if (reinstall) u.prepared = r.prepared;
        u.binding = r.binding;
        strcpy(u.root_path, r.root_path);
        strcpy(u.partuuid, r.partuuid);
    }
    if (inspecting) {
        if (u.success) strcpy(u.message, "Recovery inspection complete");
        else snprintf(u.message, sizeof(u.message), "Inspection failed at %s (%d): %.72s", install_stage_name(r.stage),
                      r.error, r.detail ? r.detail : "Check disk and installation media");
    } else if (u.success && fresh_pending) {
        strcpy(u.message, "ESP repair verified. Inspect again before continuing the fresh installation.");
    } else if (u.success && runtime_pending) {
        strcpy(u.message, "ESP repair verified. Inspect again and confirm runtime repair separately.");
    } else if (u.success && repaired_pending) {
        strcpy(u.message, "ESP repair verified. Inspect again before clearing the record.");
    } else if (u.committed_pending) {
        snprintf(u.message, sizeof(u.message), "System committed. Finalization failed at %s.", install_stage_name(r.stage));
        strcpy(u.root_path, r.root_path);
        strcpy(u.partuuid, r.partuuid);
    } else if (!confirmation) {
        if (!matched && (r.checked_disk[0] || r.refusal || r.error == INSTALL_OK))
            u.preview = install_preview_result(&(install_result_t){.error = INSTALL_CHANGED});
        else u.preview = install_preview_result(&r);
        snprintf(u.message, sizeof(u.message), "Preflight %s: %.108s", u.success ? "passed" : "failed",
                 u.success ? u.preview.layout : u.preview.status);
    } else if (u.success) {
        strcpy(u.message, request.operation == RECOVER_RUNTIME ? "Runtime repair verified" :
               request.operation == RECOVER_CLEANUP || (reinstall && r.prepared.action == REINSTALL_FINALIZE) ?
               "Recovery record cleared and verified" : esp_only ? "UEFI repair verified" : "Installation verified");
    } else {
        u.safe_to_reselect = !recover && r.error != INSTALL_OK &&
            r.state == DISK_UNCHANGED && (r.cleanup == CLEANUP_OK || r.cleanup == CLEANUP_NOT_NEEDED);
        /* /install can become unavailable between preflight and mkdir. */
        if (u.safe_to_reselect && matched && r.refusal == REFUSAL_MOUNTPOINT)
            u.preview = install_preview_result(&r);
        const char *reason = r.error == INSTALL_CHANGED ? "disk inventory changed" :
            r.error == INSTALL_TARGET ? "private mountpoint /install unavailable" :
            r.error == INSTALL_EXISTING_NODES ? "fresh disk required" :
            r.detail ? r.detail : esp_only ? "UEFI repair incomplete" : "installation incomplete";
        snprintf(u.message, sizeof(u.message), "Failed at %s (%d): %.56s", install_stage_name(r.stage), r.error, reason);
    }
    snprintf(u.outcome, sizeof(u.outcome), "%s Cleanup: %s.",
             inspecting ? "Read-only inspection." : u.success && runtime_pending ? "Runtime repair pending." :
             u.success && (fresh_pending || repaired_pending) ? "Recovery record retained." :
             u.committed_pending ? "Do not erase or reinstall." :
             r.state == DISK_UNCHANGED ? "Disk unchanged." : u.success ? (esp_only ? "ESP repaired." :
             request.operation == RECOVER_RUNTIME ? "Runtime repaired." :
             request.operation == RECOVER_CLEANUP || r.prepared.action == REINSTALL_FINALIZE ? "Recovery record cleared." : "Disk installed.") :
             esp_only ? "ESP may be incomplete." : "Disk may be partially modified.",
             r.cleanup == CLEANUP_FAILED ? "FAILED" : r.cleanup == CLEANUP_OK ? "OK" : "not needed");
    gui_log_write(&w.log, w.path, &u);
    if (fclose(log) != 0 || w.log.failed) gui_log_failure(&u);
    publish(&w, &u);
    _exit(u.success ? 0 : 1);
}

static bool start(install_gui_controller_t *c, const char *confirmation, const char **error) {
    FILE *log = gui_log_open();
    if (!log) {
        if (error) *error = "Request failed: cannot open " INSTALL_GUI_LOG;
        return false;
    }
    int ends[2];
    if (pipe(ends)) {
        if (fclose(log) && error) *error = "Request failed: cannot close " INSTALL_GUI_LOG;
        return false;
    }
    int flags = fcntl(ends[1], F_GETFL);
    if (flags < 0 || fcntl(ends[1], F_SETFL, flags | O_NONBLOCK) < 0) {
        close(ends[0]);
        close(ends[1]);
        if (fclose(log) && error) *error = "Request failed: cannot close " INSTALL_GUI_LOG;
        return false;
    }
    c->child = fork();
    if (!c->child) {
        close(ends[0]);
        worker(c, ends[1], confirmation, log);
    }
    c->log_close_failed = fclose(log) != 0;
    close(ends[1]);
    if (c->child < 0) {
        close(ends[0]);
        return false;
    }
    c->fd = ends[0];
    c->writing = confirmation != NULL;
    c->next = (install_gui_update_t){0};
    return true;
}

install_gui_controller_t *install_gui_preflight(const install_view_t *view, install_profile_t profile,
                                                int client_fd, const char **error) {
    if (error) *error = NULL;
    if (!view || !view->devices || !view->selected || view->count <= 0 || (unsigned)view->mode > GUI_RECOVER ||
        (profile != PROFILE_CLI && !(profile == PROFILE_DESKTOP && view->desktop))) return NULL;
    int i = 0;
    while (i < view->count && view->selected != &view->devices[i]) ++i;
    if (i == view->count || view->selected->is_partition) return NULL;
    install_gui_controller_t *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->count = view->count;
    c->inventory = calloc(c->count, sizeof(device_t));
    if (!c->inventory) {
        free(c);
        return NULL;
    }
    /* Attribute labels are static; parent links point inside the allocation. */
    for (int j = 0; j < c->count; ++j) {
        device_t *d = &c->inventory[j];
        *d = view->devices[j];
        if (d->disk) d->disk = c->inventory + (d->disk - view->devices);
    }
    c->client_fd = client_fd;
    c->mode = view->mode;
    c->layout = view->layout;
    c->config = view->config ? *view->config : install_config_defaults();
    c->profile = profile;
    c->replace_partitions = view->replace_partitions;
    snprintf(c->path, sizeof(c->path), "/dev/%s", view->selected->name);
    if (start(c, NULL, error)) return c;
    free(c->inventory);
    free(c);
    return NULL;
}

bool install_gui_account(install_gui_controller_t *c, const install_account_t *account) {
    if (!c || c->mode != GUI_FRESH || c->writing || !c->passed || !install_account_valid(account)) return false;
    c->account = *account;
    return true;
}

bool install_gui_install(install_gui_controller_t *c, const char *confirmation, const char **error) {
    if (error) *error = NULL;
    if (!c || c->writing || !c->passed) return false;
    c->passed = false;
    bool started = confirmation && !strcmp(c->path, confirmation) &&
        (c->mode != GUI_FRESH || install_account_valid(&c->account)) && start(c, confirmation, error);
    /* Only the forked worker may still use this one-shot authorization. */
    if (c->mode == GUI_RECOVER) c->recovery = (install_recovery_t){0};
    return started;
}

int install_gui_fd(const install_gui_controller_t *c) {
    return c ? c->fd : -1;
}

const char *install_gui_runtime_path(const install_gui_controller_t *c, unsigned index) {
    return c && c->paths && index < c->recovery.runtime.count ? c->paths[index] : NULL;
}

static bool receive_update(install_gui_controller_t *c, install_gui_update_t *update, int options) {
    if (!c) return false;
    if (!c->awaiting_exit) {
        if (c->fd < 0) return false;
        ssize_t n = read(c->fd, (char *)&c->next + c->used, sizeof(c->next) - c->used);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) return false;
        if (n > 0) {
            c->used += n;
            if (c->used < sizeof(c->next)) return false;
            c->used = 0;
            if (!c->next.final) {
                *update = c->next;
                return true;
            }
        }
        c->received_final = n > 0;
        close(c->fd);
        c->fd = -1;
        c->awaiting_exit = true;
    }
    int status;
    pid_t pid = waitpid(c->child, &status, options);
    if (!pid || (pid < 0 && errno == EINTR)) return false;
    c->awaiting_exit = false;
    bool lost = !c->received_final || pid != c->child || !WIFEXITED(status) ||
                WEXITSTATUS(status) != (c->next.success ? 0 : 1);
    if (lost) {
        *update = (install_gui_update_t){.final = true, .message = "Worker lost"};
        if (c->mode == GUI_RECOVER) update->recovery.commit = IDENTITY_UNCHECKED;
        strcpy(update->outcome, c->writing ? "Disk may be partially modified. Cleanup unknown." :
                                              "Disk unchanged. Cleanup unknown.");
        if (c->writing && c->mode == GUI_RECOVER && c->recovery.state == RECOVERY_FRESH_ESP)
            strcpy(update->outcome, "ESP repair unconfirmed. Keep the ISO attached and inspect again.");
    } else *update = c->next;
    if (c->log_close_failed) gui_log_failure(update);
    update->reinspect = (c->writing || c->mode != GUI_RECOVER) &&
        (lost || update->committed_pending || (c->writing && c->mode == GUI_RECOVER) ||
         (c->writing && !update->success && !update->safe_to_reselect));
    c->passed = update->success && !(c->writing && c->mode == GUI_RECOVER &&
                                    c->recovery.state == RECOVERY_FRESH_ESP);
    if (c->mode == GUI_RECOVER && !c->writing) {
        const install_recovery_t *r = &update->recovery;
        c->passed = update->success && r->allowed && r->allowed == install_recovery_operation(r->state) &&
                    !strcmp(r->disk, c->path);
        if (c->passed && (r->allowed == RECOVER_RUNTIME || r->state == RECOVERY_ESP_THEN_RUNTIME) && r->runtime.count &&
            !(c->paths = install_runtime_paths(r))) {
            c->passed = update->success = false;
            strcpy(update->message, "Cannot resolve the complete repair plan. Inspect the ISO again.");
        }
        if (c->passed) c->recovery = update->recovery;
        else update->recovery.allowed = RECOVER_NONE;
    }
    if (c->mode == GUI_REPAIR && !c->writing && c->passed) c->binding = update->binding;
    if (c->mode == GUI_REINSTALL && !c->writing && c->passed) c->prepared = update->prepared;
    return true;
}

bool install_gui_receive_async(install_gui_controller_t *c, install_gui_update_t *update) {
    return receive_update(c, update, WNOHANG);
}

bool install_gui_receive(install_gui_controller_t *c, install_gui_update_t *update) {
    return receive_update(c, update, 0);
}

bool install_gui_finish(install_gui_controller_t *c) {
    if (!c) return false;
    install_gui_update_t update;
    while (c->fd >= 0 || c->awaiting_exit) install_gui_receive(c, &update);
    bool verified = c->writing && c->passed;
    free(c->paths);
    free(c->inventory);
    free(c);
    return verified;
}
