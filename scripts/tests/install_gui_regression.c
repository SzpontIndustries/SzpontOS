/* Exercise the real pipe reader with controlled frame boundaries and exits. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

static int worker_pipe[2];
static int fail_fork;

static int tracked_pipe(int ends[2]) {
    if (pipe(ends)) return -1;
    worker_pipe[0] = ends[0];
    worker_pipe[1] = ends[1];
    return 0;
}

static pid_t controlled_fork(void) {
    if (!fail_fork) return fork();
    fail_fork = 0;
    errno = EAGAIN;
    return -1;
}

#define pipe tracked_pipe
#define fork controlled_fork
#define INSTALL_GUI_LOG "gui-test.log"
#include "userland/szpontinstall/install_gui_controller.c"
#undef fork
#undef pipe

static int calls[2];
static enum { PASS, FAIL, LOST } preflight;
static install_state_t state;
static install_error_t error;
static install_profile_t profile;

install_result_t install_run_checked(const install_request_t *request, install_progress_t report, void *ctx,
                                     const device_t *devices, int count) {
    assert(write(calls[1], request->mode == INSTALL_PREFLIGHT ? "P" : "I", 1) == 1);
    assert(count == 2 && devices[0].size == 123 && devices[1].disk == devices);
    assert(!strcmp(request->disk, "/dev/sda") && request->profile == profile);
    if (request->mode == INSTALL_PREFLIGHT) {
        assert(!request->confirm_erase);
        if (preflight == LOST) _exit(9);
        return (install_result_t){.stage = STAGE_PREFLIGHT,
                                  .error = preflight == FAIL ? INSTALL_CHANGED : INSTALL_OK};
    }
    assert(request->mode == INSTALL_UEFI && !strcmp(request->confirm_erase, request->disk));
    install_result_t result = {.stage = STAGE_COPY, .state = DISK_INSTALL_VERIFIED};
    report(ctx, &result, 0, 7, 7);
    result.stage = STAGE_CLEANUP;
    result.state = state;
    result.error = error;
    result.cleanup = CLEANUP_OK;
    return result;
}

static void protocol(bool truncated, int code) {
    int ends[2];
    assert(!pipe(ends));
    install_gui_controller_t c = {.fd = ends[0], .writing = true};
    install_gui_update_t frame = {.final = true, .success = true}, out = {0};
    size_t part = sizeof(frame) / 2;
    assert(write(ends[1], &frame, part) == (ssize_t)part);
    assert(!install_gui_receive(&c, &out) && !out.final);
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
    assert(out.final && out.success == (!truncated && !code));
    assert(install_gui_fd(&c) == -1);
    assert(waitpid(c.child, NULL, WNOHANG) == -1 && errno == ECHILD);
}

static void check_closed(void) {
    for (int i = 0; i < 2; ++i)
        assert(fcntl(worker_pipe[i], F_GETFD) == -1 && errno == EBADF);
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
}

static install_gui_controller_t *begin(install_profile_t selected) {
    assert(!pipe(calls));
    profile = selected;
    device_t disks[] = {{.name = "sda", .size = 123}, {.name = "sda1", .is_partition = true, .disk = disks}};
    install_view_t view = {.devices = disks, .selected = disks, .count = 2, .desktop = true};
    install_gui_controller_t *c = install_gui_preflight(&view, profile, -1);
    assert(c && !install_gui_install(c, "/dev/sda"));
    disks[0].size++;
    install_gui_update_t u;
    assert(install_gui_receive(c, &u) && u.final && u.success == (preflight == PASS));
    if (preflight == FAIL) assert(u.preview.stale && strstr(u.message, "Preflight failed"));
    if (preflight == LOST) assert(!strcmp(u.message, "Worker lost"));
    assert(install_gui_fd(c) == -1);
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
    assert(!install_gui_install(c, confirmation));
    assert(!fail_fork && install_gui_fd(c) == -1);
    assert(!install_gui_install(c, "/dev/sda"));
    finish(c, false, "P");
}

static void run(install_profile_t selected, install_state_t final_state, install_error_t final_error, bool detached) {
    install_gui_controller_t *c = begin(selected);
    state = final_state;
    error = final_error;
    assert(install_gui_install(c, "/dev/sda"));
    bool expected = state == DISK_INSTALL_VERIFIED && error == INSTALL_OK;
    if (!detached) {
        install_gui_update_t u;
        assert(install_gui_receive(c, &u) && !u.final && u.done == 7 && u.total == 7);
        assert(install_gui_receive(c, &u) && u.final && u.success == expected);
        assert(!install_gui_install(c, "/dev/sda"));
    }
    finish(c, expected, "PI");
}

int main(void) {
    protocol(true, 0);
    protocol(false, 9);
    protocol(false, 0);
    reject(NULL, false);
    reject("", false);
    reject("/dev/sdb", false);
    reject("/dev/sda ", false);
    reject("/dev/sda", true);
    preflight = LOST;
    reject("/dev/sda", false);
    preflight = FAIL;
    reject("/dev/sda", false);
    preflight = PASS;
    run(PROFILE_CLI, DISK_INSTALL_VERIFIED, INSTALL_OK, false);
    run(PROFILE_CLI, DISK_DEPLOYED, INSTALL_OK, false);
    run(PROFILE_DESKTOP, DISK_INSTALL_VERIFIED, INSTALL_CLEANUP, false);
    assert(!remove(INSTALL_GUI_LOG));
    run(PROFILE_DESKTOP, DISK_INSTALL_VERIFIED, INSTALL_OK, true);
    FILE *log = fopen(INSTALL_GUI_LOG, "r");
    char line[512];
    assert(log && fgets(line, sizeof(line), log) && strstr(line, "Preflight passed"));
    assert(fgets(line, sizeof(line), log) && strstr(line, "Ext2: copying system 7/7 manifest entries"));
    assert(fgets(line, sizeof(line), log) && strstr(line, "Installation verified Disk installed. Cleanup: OK."));
    fclose(log);
    puts("PASS installer GUI worker protocol, pinned selection and detached completion");
}
