/* Exercise the real pipe reader with controlled frame boundaries and exits. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <unistd.h>

static int worker_pipe[2];
static int fail_fork;
static int log_fd = -1, forks;
static enum { NORMAL, NO_STREAM, WRITE_ERROR, FINAL_FLUSH, CLOSE_ERROR, PARENT_CLOSE_ERROR } fault;
static pid_t parent;
static int stalled[2] = {-1, -1};

static int tracked_poll(struct pollfd *fds, nfds_t count, int timeout) {
    if (stalled[1] >= 0) {
        assert(count == 1 && fds->fd == worker_pipe[1] && fds->events == POLLOUT);
        assert(timeout > 0 && fcntl(log_fd, F_GETFD) == -1 && errno == EBADF);
        assert(write(stalled[1], "F", 1) == 1);
        stalled[1] = -1; /* Keep the descriptor open: EOF signals worker exit. */
    }
    return poll(fds, count, timeout);
}

static FILE *tracked_fdopen(int fd, const char *mode) {
    log_fd = fd;
    assert(fcntl(fd, F_GETFL) & O_APPEND);
    assert(fcntl(fd, F_GETFD) & FD_CLOEXEC);
    return fault == NO_STREAM ? NULL : fdopen(fd, mode);
}

static int controlled_flush(FILE *stream) {
    static unsigned flushes;
    if (fault == FINAL_FLUSH && ++flushes == 2) return EOF;
    return fflush(stream);
}

static int controlled_close(FILE *stream) {
    int rc = fclose(stream);
    if (fault == PARENT_CLOSE_ERROR && getpid() == parent) return EOF;
    return fault == CLOSE_ERROR && getpid() != parent ? EOF : rc;
}

static int tracked_pipe(int ends[2]) {
    if (pipe(ends)) return -1;
    worker_pipe[0] = ends[0];
    worker_pipe[1] = ends[1];
    return 0;
}

static pid_t controlled_fork(void) {
    ++forks;
    if (!fail_fork) return fork();
    fail_fork = 0;
    errno = EAGAIN;
    return -1;
}

#define pipe tracked_pipe
#define poll tracked_poll
#define fork controlled_fork
#define fdopen tracked_fdopen
#define fflush controlled_flush
#define fclose controlled_close
#define INSTALL_GUI_LOG "gui-test.log"
#include "userland/szpontinstall/install_gui_controller.c"
#undef fclose
#undef fflush
#undef fdopen
#undef fork
#undef pipe
#undef poll

static int calls[2];
static int resume[2] = {-1, -1};
typedef enum { PASS, REFUSED, MOUNTED, UNKNOWN_MOUNT, PRIVATE_BUSY, WRONG_DISK, CHANGED, LOST } preflight_t;
static preflight_t preflight;
static install_state_t state;
static install_error_t error;
static install_profile_t profile;
static const install_result_t *revalidation;

install_result_t install_run_checked(const install_request_t *request, install_progress_t report, void *ctx,
                                     const device_t *devices, int count) {
    assert(write(calls[1], request->mode == INSTALL_PREFLIGHT ? "P" : "I", 1) == 1);
    assert(count == 2 && devices[0].size == 123 && devices[1].disk == devices);
    assert(!strcmp(request->disk, "/dev/sda") && request->profile == profile);
    if (request->mode == INSTALL_PREFLIGHT) {
        assert(!request->confirm_erase);
        if (preflight == LOST) _exit(9);
        static const install_refusal_t reasons[] = {
            [REFUSED] = REFUSAL_PARTITIONS, [MOUNTED] = REFUSAL_MOUNTED,
            [UNKNOWN_MOUNT] = REFUSAL_MOUNT_UNKNOWN, [PRIVATE_BUSY] = REFUSAL_MOUNTPOINT,
            [WRONG_DISK] = REFUSAL_PARTITIONS, [CHANGED] = REFUSAL_NONE
        };
        install_result_t result = {.stage = STAGE_TARGET, .state = DISK_UNCHANGED,
            .refusal = reasons[preflight], .error = preflight == CHANGED ? INSTALL_CHANGED :
                preflight == PRIVATE_BUSY ? INSTALL_TARGET : preflight == PASS ? INSTALL_OK :
                reasons[preflight] == REFUSAL_PARTITIONS ? INSTALL_EXISTING_NODES : INSTALL_UNSAFE};
        strcpy(result.checked_disk, preflight == WRONG_DISK ? "/dev/sdb" : request->disk);
        return result;
    }
    assert(request->mode == INSTALL_UEFI && !strcmp(request->confirm_erase, request->disk));
    install_result_t result = {.stage = STAGE_COPY, .state = DISK_INCOMPLETE};
    if (stalled[1] >= 0) {
        int fd = ((worker_t *)ctx)->fd;
        int flags = fcntl(fd, F_GETFL);
        assert(flags >= 0 && (flags & O_NONBLOCK));
        install_gui_update_t frame = {.stage = STAGE_COPY, .total = 99};
        while (write(fd, &frame, sizeof(frame)) == (ssize_t)sizeof(frame)) ++frame.done;
        assert(errno == EAGAIN && frame.done > 0);
        assert(write(stalled[1], &frame.done, sizeof(frame.done)) == sizeof(frame.done));
    }
    int saved = -1;
    if (fault == WRITE_ERROR) {
        saved = dup(log_fd);
        assert(saved >= 0 && dup2(calls[0], log_fd) == log_fd);
    }
    if (revalidation) report(ctx, revalidation, 0, 0, 0);
    else report(ctx, &result, 0, 7, 7);
    if (saved >= 0) {
        /* Restore writability: a later successful write must not hide the error. */
        assert(dup2(saved, log_fd) == log_fd && !close(saved));
        clearerr(((worker_t *)ctx)->log.stream);
    }
    if (revalidation) return *revalidation;
    result.stage = STAGE_CLEANUP;
    if (stalled[1] >= 0) {
        result.stage = STAGE_SYNC_SYSTEM;
        report(ctx, &result, 0, 0, 0);
        result.stage = STAGE_VERIFY;
        report(ctx, &result, 0, 7, 7);
        result.stage = STAGE_CLEANUP;
    } else if (resume[0] >= 0) {
        /* EOF releases us only after the controller has dropped the last reader. */
        char byte;
        assert(!close(resume[1]));
        assert(read(resume[0], &byte, 1) == 0);
        assert(!close(resume[0]));
        result.stage = STAGE_SYNC_SYSTEM;
        report(ctx, &result, 0, 0, 0);
        assert(((worker_t *)ctx)->fd == -1);
        assert(fcntl(worker_pipe[1], F_GETFD) == -1 && errno == EBADF);
        result.stage = STAGE_VERIFY;
        report(ctx, &result, 0, 7, 7);
    }
    result.state = state;
    result.error = error;
    result.cleanup = CLEANUP_OK;
    return result;
}

static void protocol(bool truncated, int code, bool refusal) {
    int ends[2];
    assert(!pipe(ends));
    install_gui_controller_t c = {.fd = ends[0], .writing = true};
    install_gui_update_t frame = {.final = true, .success = !refusal, .safe_to_reselect = refusal}, out = {0};
    size_t part = sizeof(frame) / 2;
    assert(write(ends[1], &frame, part) == (ssize_t)part);
    assert(!install_gui_receive(&c, &out) && !out.final && !out.safe_to_reselect);
    c.child = fork();
    assert(c.child >= 0);
    if (!c.child) {
        if (!truncated) {
            size_t left = sizeof(frame) - part;
            assert(write(ends[1], (char *)&frame + part, left) == (ssize_t)left);
        }
        _exit(code);
    }
    close(ends[1]);
    while (!install_gui_receive(&c, &out)) {}
    assert(out.final && out.success == (!refusal && !truncated && !code));
    assert(out.safe_to_reselect == (refusal && !truncated && code == 1));
    assert(install_gui_fd(&c) == -1);
    assert(waitpid(c.child, NULL, WNOHANG) == -1 && errno == ECHILD);
}

static void check_closed(void) {
    assert(log_fd >= 0 && fcntl(log_fd, F_GETFD) == -1 && errno == EBADF);
    for (int i = 0; i < 2; ++i)
        assert(fcntl(worker_pipe[i], F_GETFD) == -1 && errno == EBADF);
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
}

static install_gui_controller_t *begin(install_profile_t selected) {
    assert(!pipe(calls));
    profile = selected;
    device_t disks[] = {{.name = "sda", .size = 123}, {.name = "sda1", .is_partition = true, .disk = disks}};
    install_view_t view = {.devices = disks, .selected = disks, .count = 2, .desktop = true};
    install_gui_controller_t *c = install_gui_preflight(&view, profile, -1, NULL);
    assert(c && install_gui_fd(c) == worker_pipe[0]);
    assert(!install_gui_install(c, "/dev/sda", NULL));
    disks[0].size++;
    install_gui_update_t u;
    assert(install_gui_receive(c, &u) && u.final && u.success == (preflight == PASS));
    assert(!u.safe_to_reselect && u.preview.stale == (preflight == CHANGED || preflight == WRONG_DISK));
    if (preflight == PASS || preflight == LOST || u.preview.stale)
        assert(!u.preview.refusal && !u.preview.advice[0] && !u.preview.command[0]);
    if (preflight == LOST) {
        assert(!strcmp(u.message, "Worker lost"));
        assert(!strcmp(u.outcome, "Disk unchanged. Cleanup unknown."));
    } else {
        assert(u.stage == STAGE_TARGET);
        assert(!strcmp(u.outcome, "Disk unchanged. Cleanup: not needed."));
        if (preflight == PASS) {
            assert(!strcmp(u.preview.status, "Preflight passed. Disk unchanged."));
            static install_account_t account;
            if (!account.name[0])
                assert(!install_account_prepare(&account, "tester", "Test User", "test account", "test account"));
            assert(install_gui_account(c, &account));
        } else {
            const char *reason = u.preview.status;
            if (u.preview.stale) assert(!strcmp(reason, "Inventory changed. Refresh and select again."));
            else {
                assert(strstr(reason, "/dev/sda") && u.preview.advice[0]);
                if (preflight == REFUSED) {
                    assert(u.preview.refusal == REFUSAL_PARTITIONS && strstr(reason, "Existing partitions"));
                    assert(strstr(u.preview.advice, "Back up") && strstr(u.preview.advice, "another empty disk"));
                    assert(!strcmp(u.preview.command, "szpontinstall --inspect --disk /dev/sda"));
                } else if (preflight == PRIVATE_BUSY) {
                    assert(u.preview.refusal == REFUSAL_MOUNTPOINT && strstr(reason, "/install"));
                    assert(!u.preview.command[0]);
                } else {
                    assert(u.preview.refusal == (preflight == MOUNTED ? REFUSAL_MOUNTED : REFUSAL_MOUNT_UNKNOWN));
                    assert(strstr(reason, preflight == MOUNTED ? "child partition is mounted" : "Unknown mount state"));
                    assert(!strcmp(u.preview.command, "szpontinstall --list"));
                }
            }
            assert(!strncmp(u.message, "Preflight failed: ", strlen("Preflight failed: ")));
            assert(!strcmp(u.message + strlen("Preflight failed: "), reason));
        }
    }
    assert(install_gui_fd(c) == -1 && !install_gui_receive(c, &u));
    check_closed();
    return c;
}

static void finish(install_gui_controller_t *c, bool verified, const char *expected_calls) {
    assert(install_gui_finish(c) == verified);
    check_closed();
    close(calls[1]);
    char mode;
    while (*expected_calls)
        assert(read(calls[0], &mode, 1) == 1 && mode == *expected_calls++);
    assert(read(calls[0], &mode, 1) == 0);
    close(calls[0]);
}

static void reject(const char *confirmation, bool fail_start) {
    install_gui_controller_t *c = begin(PROFILE_CLI);
    fail_fork = fail_start;
    assert(!install_gui_install(c, confirmation, NULL));
    assert(!fail_fork && install_gui_fd(c) == -1);
    assert(!install_gui_install(c, "/dev/sda", NULL));
    finish(c, false, "P");
}

static void revalidate(install_state_t disk, install_error_t failure, int cleanup, int log_fault, bool safe) {
    install_gui_controller_t *c = begin(PROFILE_CLI);
    install_result_t result = {.stage = STAGE_REVALIDATE, .state = disk, .error = failure, .cleanup = cleanup};
    revalidation = &result;
    fault = log_fault;
    assert(install_gui_install(c, "/dev/sda", NULL));
    fault = NORMAL;
    revalidation = NULL;
    install_gui_update_t u;
    assert(install_gui_receive(c, &u) && !u.final && !u.safe_to_reselect);
    assert(install_gui_receive(c, &u) && u.final && !u.success && u.safe_to_reselect == safe);
    assert(!u.preview.refusal && !u.preview.command[0] && !u.preview.advice[0]);
    if (disk == DISK_INCOMPLETE)
        assert(!strcmp(u.outcome, cleanup == CLEANUP_FAILED ? "Disk may be partially modified. Cleanup: FAILED." :
                                                             "Disk may be partially modified. Cleanup: OK."));
    assert(!install_gui_install(c, "/dev/sda", NULL));
    finish(c, false, "PI");
}

static void run(install_profile_t selected, install_state_t final_state, install_error_t final_error, bool detached) {
    install_gui_controller_t *c = begin(selected);
    state = final_state;
    error = final_error;
    assert(install_gui_install(c, "/dev/sda", NULL));
    bool expected = state == DISK_INSTALL_VERIFIED && error == INSTALL_OK;
    if (!detached) {
        install_gui_update_t u;
        assert(install_gui_receive(c, &u) && !u.final && u.done == 7 && u.total == 7);
        assert(install_gui_receive(c, &u) && u.final && u.success == expected);
        if (expected) assert(!strcmp(u.message, "Installation verified"));
        assert(!u.safe_to_reselect);
        assert(!install_gui_install(c, "/dev/sda", NULL));
    }
    finish(c, expected, "PI");
}

static void retry_preflight(install_profile_t selected, preflight_t failure) {
    preflight = failure;
    install_gui_controller_t *c = begin(selected);
    int before = forks;
    const char *message = "unset";
    assert(!install_gui_install(c, "/dev/sda", &message) && !message);
    assert(!install_gui_install(c, "/dev/sda", NULL));
    assert(forks == before && install_gui_fd(c) == -1);
    finish(c, false, "P");

    preflight = PASS;
    run(selected, DISK_INSTALL_VERIFIED, INSTALL_OK, false);
}

static void check_log(bool disconnected, bool success) {
    FILE *log = fopen(INSTALL_GUI_LOG, "r");
    char line[512];
    assert(log && fgets(line, sizeof(line), log) && strstr(line, "Preflight passed"));
    assert(fgets(line, sizeof(line), log) && strstr(line, "Ext2: copying system 7/7 manifest entries"));
    if (disconnected) {
        assert(fgets(line, sizeof(line), log) && strstr(line, "Ext2: synchronizing system files"));
        assert(fgets(line, sizeof(line), log) && strstr(line, "Ext2: verifying system 7/7 manifest entries"));
    }
    assert(fgets(line, sizeof(line), log));
    if (success) {
        assert(!strcmp(line, "/dev/sda Installation verified Disk installed. Cleanup: OK.\n"));
    } else {
        assert(strstr(line, "Failed at Ext2: verifying system") && !strstr(line, "Installation verified"));
        assert(strstr(line, "Disk may be partially modified. Cleanup: OK.\n"));
    }
    assert(fgetc(log) == EOF && feof(log));
    assert(!fclose(log));
}

static void lost_reader(bool success) {
    assert(!remove(INSTALL_GUI_LOG));
    install_gui_controller_t *c = begin(PROFILE_CLI);
    state = success ? DISK_INSTALL_VERIFIED : DISK_INCOMPLETE;
    error = success ? INSTALL_OK : INSTALL_VERIFICATION;
    assert(!pipe(resume));
    assert(install_gui_install(c, "/dev/sda", NULL));
    assert(!close(resume[0]));
    install_gui_update_t u;
    assert(install_gui_receive(c, &u) && !u.final && u.stage == STAGE_COPY);
    assert(!close(c->fd));
    c->fd = -1;
    assert(!close(resume[1]));
    resume[0] = resume[1] = -1;

    int status;
    assert(waitpid(c->child, &status, 0) == c->child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == (success ? 0 : 1));
    /* No final frame reached the controller, even on worker success. */
    finish(c, false, "PI");

    check_log(true, success);
}

static void unavailable_log(void) {
    install_gui_controller_t *c = begin(PROFILE_CLI);
    int before = forks;
    const char *message;
    assert(!remove(INSTALL_GUI_LOG) && !symlink("missing-target", INSTALL_GUI_LOG));
    assert(!install_gui_install(c, "/dev/sda", &message));
    assert(message && !strcmp(message, "Request failed: cannot open " INSTALL_GUI_LOG));
    assert(access("missing-target", F_OK) < 0 && errno == ENOENT);
    assert(!unlink(INSTALL_GUI_LOG));
    assert(!install_gui_install(c, "/dev/sda", NULL));
    finish(c, false, "P");

    device_t disk = {.name = "sda"};
    install_view_t view = {.devices = &disk, .selected = &disk, .count = 1};
    fault = NO_STREAM;
    assert(!install_gui_preflight(&view, PROFILE_CLI, -1, &message));
    assert(message && !strcmp(message, "Request failed: cannot open " INSTALL_GUI_LOG));
    assert(forks == before);
    check_closed();
    fault = NORMAL;
}

static void log_failure(int failure) {
    assert(!chmod(INSTALL_GUI_LOG, 0644));
    install_gui_controller_t *c = begin(PROFILE_CLI);
    struct stat st;
    assert(!stat(INSTALL_GUI_LOG, &st) && (st.st_mode & 07777) == 0600);
    state = DISK_INSTALL_VERIFIED;
    error = INSTALL_OK;
    fault = failure;
    assert(install_gui_install(c, "/dev/sda", NULL));
    fault = NORMAL;
    install_gui_update_t u;
    assert(install_gui_receive(c, &u) && !u.final);
    assert(install_gui_receive(c, &u) && u.final && !u.success);
    assert(!strcmp(u.message, "Request failed: cannot write " INSTALL_GUI_LOG));
    assert(!strstr(u.outcome, "Disk installed"));
    finish(c, false, "PI");
}

static void blocked_reader(bool recover) {
    alarm(5);
    assert(!remove(INSTALL_GUI_LOG));
    install_gui_controller_t *c = begin(PROFILE_CLI);
    assert(!pipe(stalled));
    state = DISK_INSTALL_VERIFIED;
    error = INSTALL_OK;
    assert(install_gui_install(c, "/dev/sda", NULL));
    assert(!close(stalled[1]));
    unsigned frames;
    char marker;
    assert(read(stalled[0], &frames, sizeof(frames)) == sizeof(frames));
    assert(read(stalled[0], &marker, 1) == 1 && marker == 'F');
    check_log(true, true);
    if (!recover) assert(read(stalled[0], &marker, 1) == 0);
    assert(!close(stalled[0]));
    stalled[0] = stalled[1] = -1;

    install_gui_update_t u;
    for (unsigned i = 0; i < frames; ++i) {
        assert(install_gui_receive(c, &u) && !u.final && u.stage == STAGE_COPY);
        assert(u.done == i && u.total == 99);
    }
    assert(install_gui_receive(c, &u) && u.final && u.success == recover);
    assert(!u.safe_to_reselect);
    assert(!strcmp(u.message, recover ? "Installation verified" : "Worker lost"));
    finish(c, recover, "PI");
    alarm(0);
}

int main(void) {
    parent = getpid();
    /* An inherited ignore or mask must not hide a missing worker SIGPIPE handler. */
    sigset_t signals;
    assert(signal(SIGPIPE, SIG_DFL) != SIG_ERR);
    assert(!sigemptyset(&signals) && !sigaddset(&signals, SIGPIPE));
    assert(!sigprocmask(SIG_UNBLOCK, &signals, NULL));
    protocol(true, 0, false);
    protocol(false, 9, false);
    protocol(false, 0, false);
    protocol(true, 1, true);
    protocol(false, 0, true);
    protocol(false, 9, true);
    protocol(false, 1, true);
    unavailable_log();
    log_failure(WRITE_ERROR);
    log_failure(FINAL_FLUSH);
    log_failure(CLOSE_ERROR);
    reject(NULL, false);
    reject("", false);
    reject("/dev/sdb", false);
    reject("/dev/sda ", false);
    reject("/dev/sda", true);
    const preflight_t failures[] = {REFUSED, MOUNTED, UNKNOWN_MOUNT, PRIVATE_BUSY, WRONG_DISK, CHANGED, LOST};
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
        retry_preflight(PROFILE_CLI, failures[i]);
        retry_preflight(PROFILE_DESKTOP, failures[i]);
    }
    revalidate(DISK_UNCHANGED, INSTALL_CHANGED, CLEANUP_OK, NORMAL, true);
    revalidate(DISK_UNCHANGED, INSTALL_EXISTING_NODES, CLEANUP_NOT_NEEDED, NORMAL, true);
    revalidate(DISK_INCOMPLETE, INSTALL_CHANGED, CLEANUP_OK, NORMAL, false);
    revalidate(DISK_INCOMPLETE, INSTALL_EXISTING_NODES, CLEANUP_FAILED, NORMAL, false);
    revalidate(DISK_INCOMPLETE, INSTALL_TARGET, CLEANUP_FAILED, CLOSE_ERROR, false);
    revalidate(DISK_UNCHANGED, INSTALL_CHANGED, CLEANUP_FAILED, NORMAL, false);
    revalidate(DISK_UNCHANGED, INSTALL_OK, CLEANUP_OK, NORMAL, false);
    revalidate(DISK_UNCHANGED, INSTALL_CHANGED, CLEANUP_OK, WRITE_ERROR, false);
    revalidate(DISK_UNCHANGED, INSTALL_CHANGED, CLEANUP_OK, FINAL_FLUSH, false);
    revalidate(DISK_UNCHANGED, INSTALL_CHANGED, CLEANUP_OK, CLOSE_ERROR, false);
    revalidate(DISK_UNCHANGED, INSTALL_CHANGED, CLEANUP_OK, PARENT_CLOSE_ERROR, false);
    run(PROFILE_CLI, DISK_DEPLOYED, INSTALL_OK, false);
    run(PROFILE_DESKTOP, DISK_INSTALL_VERIFIED, INSTALL_CLEANUP, false);
    assert(!remove(INSTALL_GUI_LOG));
    run(PROFILE_DESKTOP, DISK_INSTALL_VERIFIED, INSTALL_OK, true);
    check_log(false, true);
    lost_reader(true);
    lost_reader(false);
    blocked_reader(true);
    blocked_reader(false);
    puts("PASS installer GUI worker protocol, pinned selection, detached completion and lost reader");
}
