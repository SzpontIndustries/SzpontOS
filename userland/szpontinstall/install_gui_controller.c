#define _POSIX_C_SOURCE 200809L
#include "install_gui_controller.h"
#include "install_gui_log.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

struct install_gui_controller {
    device_t *inventory;
    int count, client_fd, fd;
    install_profile_t profile;
    char path[40];
    pid_t child;
    size_t used;
    install_gui_update_t next;
    bool writing, passed, log_close_failed;
};

typedef struct {
    progress_view_t view;
    const char *path;
    int fd;
    gui_log_t log;
} worker_t;

static void publish(worker_t *w, const install_gui_update_t *u) {
    /* Keep installing and logging even if the display process disappears. */
    for (size_t sent = 0; w->fd >= 0 && sent < sizeof(*u);) {
        ssize_t n = write(w->fd, (const char *)u + sent, sizeof(*u) - sent);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            close(w->fd);
            w->fd = -1;
            break;
        }
        sent += n;
    }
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
        .disk = c->path, .confirm_erase = confirmation, .profile = c->profile};
    install_result_t r = install_run_checked(&request, progress, &w, c->inventory, c->count);
    u.stage = r.stage;
    u.success = r.error == INSTALL_OK && (!confirmation || r.state == DISK_INSTALL_VERIFIED);
    if (!confirmation) {
        u.preview = install_preview_result(&r);
        snprintf(u.message, sizeof(u.message), "Preflight %s: %.108s", u.success ? "passed" : "failed",
                 u.success ? u.preview.layout : u.preview.status);
    } else if (u.success) {
        strcpy(u.message, "Installation verified");
    } else {
        const char *reason = r.error == INSTALL_CHANGED ? "inventory changed; select again" :
            r.error == INSTALL_EXISTING_NODES ? "fresh disk required" :
            r.detail ? r.detail : "installation incomplete";
        snprintf(u.message, sizeof(u.message), "Failed at %s (%d): %.56s", install_stage_name(r.stage), r.error, reason);
    }
    snprintf(u.outcome, sizeof(u.outcome), "%s Cleanup: %s.",
             r.state == DISK_UNCHANGED ? "Disk unchanged." : u.success ? "Disk installed." : "Disk may be partially modified.",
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
    if (!view || !view->devices || !view->selected || view->count <= 0 ||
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
    c->profile = profile;
    snprintf(c->path, sizeof(c->path), "/dev/%s", view->selected->name);
    if (start(c, NULL, error)) return c;
    free(c->inventory);
    free(c);
    return NULL;
}

bool install_gui_install(install_gui_controller_t *c, const char *confirmation, const char **error) {
    if (error) *error = NULL;
    if (!c || c->writing || !c->passed) return false;
    c->passed = false;
    return confirmation && !strcmp(c->path, confirmation) && start(c, confirmation, error);
}

int install_gui_fd(const install_gui_controller_t *c) {
    return c ? c->fd : -1;
}

bool install_gui_receive(install_gui_controller_t *c, install_gui_update_t *update) {
    if (install_gui_fd(c) < 0) return false;
    ssize_t n = read(c->fd, (char *)&c->next + c->used, sizeof(c->next) - c->used);
    if (n < 0 && errno == EINTR) return false;
    if (n > 0) {
        c->used += n;
        if (c->used < sizeof(c->next)) return false;
        c->used = 0;
        *update = c->next;
        if (!update->final) return true;
    }
    close(c->fd);
    c->fd = -1;
    int status;
    pid_t pid;
    do pid = waitpid(c->child, &status, 0); while (pid < 0 && errno == EINTR);
    if (n <= 0 || pid != c->child || !WIFEXITED(status) || WEXITSTATUS(status) != (update->success ? 0 : 1)) {
        *update = (install_gui_update_t){.final = true, .message = "Worker lost"};
        strcpy(update->outcome, c->writing ? "Disk may be partially modified. Cleanup unknown." :
                                              "Disk unchanged. Cleanup unknown.");
    }
    if (c->log_close_failed) gui_log_failure(update);
    c->passed = update->success;
    return true;
}

bool install_gui_finish(install_gui_controller_t *c) {
    if (!c) return false;
    install_gui_update_t update;
    while (c->fd >= 0) install_gui_receive(c, &update);
    bool verified = c->writing && c->passed;
    free(c->inventory);
    free(c);
    return verified;
}
