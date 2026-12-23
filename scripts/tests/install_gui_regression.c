/* Exercise the real pipe reader with controlled frame boundaries and exits. */
#define INSTALL_GUI_LOG "gui-test.log"
#include "userland/szpontinstall/install_gui_controller.c"
#include <assert.h>

static install_state_t state;
static install_error_t error;
static install_profile_t profile;

install_result_t install_run_checked(const install_request_t *request, install_progress_t report, void *ctx,
                                     const device_t *devices, int count) {
    assert(count == 2 && devices[0].size == 123 && devices[1].disk == devices);
    assert(!strcmp(request->disk, "/dev/sda") && request->profile == profile);
    if (request->mode == INSTALL_PREFLIGHT) {
        assert(!request->confirm_erase);
        return (install_result_t){.stage = STAGE_PREFLIGHT};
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

static void run(install_profile_t selected, install_state_t final_state, install_error_t final_error, bool detached) {
    profile = selected;
    state = final_state;
    error = final_error;
    device_t disks[] = {{.name = "sda", .size = 123}, {.name = "sda1", .is_partition = true, .disk = disks}};
    install_view_t view = {.devices = disks, .selected = disks, .count = 2, .desktop = true};
    install_gui_controller_t *c = install_gui_preflight(&view, profile, -1);
    assert(c && !install_gui_install(c, "/dev/sda"));
    disks[0].size++;
    install_gui_update_t u;
    assert(install_gui_receive(c, &u) && u.final && u.success);
    assert(!install_gui_install(c, "/dev/sdb") && !install_gui_install(c, "/dev/sda "));
    assert(install_gui_install(c, "/dev/sda"));
    bool expected = state == DISK_INSTALL_VERIFIED && error == INSTALL_OK;
    if (!detached) {
        assert(install_gui_receive(c, &u) && !u.final && u.done == 7 && u.total == 7);
        assert(install_gui_receive(c, &u) && u.final && u.success == expected);
        assert(!install_gui_install(c, "/dev/sda"));
    }
    assert(install_gui_finish(c) == expected);
}

int main(void) {
    protocol(true, 0);
    protocol(false, 9);
    protocol(false, 0);
    run(PROFILE_CLI, DISK_DEPLOYED, INSTALL_OK, false);
    run(PROFILE_DESKTOP, DISK_INSTALL_VERIFIED, INSTALL_CLEANUP, false);
    run(PROFILE_CLI, DISK_INSTALL_VERIFIED, INSTALL_OK, false);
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
