#ifndef INSTALL_GUI_LOG_H
#define INSTALL_GUI_LOG_H

#include "install_gui_controller.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    FILE *stream;
    bool failed;
} gui_log_t;

static FILE *gui_log_open(void) {
    int fd;
    do fd = open(INSTALL_GUI_LOG, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW |
                 O_CLOEXEC | O_NONBLOCK, 0600);
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return NULL;

    struct stat st;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        st.st_nlink <= 1 && !fchmod(fd, 0600)) {
        FILE *stream = fdopen(fd, "a");
        if (stream) return stream;
    }
    int saved = errno;
    if (!close(fd)) errno = saved;
    return NULL;
}

static void gui_log_write(gui_log_t *log, const char *path, const install_gui_update_t *u) {
    if (log->failed) return;
    if (fprintf(log->stream, "%s %s %s\n", path, u->message, u->outcome) < 0 ||
        fflush(log->stream) != 0 || ferror(log->stream)) log->failed = true;
}

static void gui_log_failure(install_gui_update_t *u) {
    bool was_success = u->success;
    u->success = false;
    u->safe_to_reselect = false;
    u->preview = (preview_result_t){0};
    snprintf(u->message, sizeof(u->message), "Request failed: cannot write %s", INSTALL_GUI_LOG);
    if (was_success)
        snprintf(u->outcome, sizeof(u->outcome), "Installation result not confirmed. Check disk before retrying.");
}

#endif
