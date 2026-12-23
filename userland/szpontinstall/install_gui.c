#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "install_interactive.h"

#define LOG_PATH "/var/log/szpontinstall-gui.log"

/* No borrowed engine pointers cross the pipe. Only the return from install_run
 * carries a final result; even a successful commit event precedes cleanup. */
typedef struct {
    install_stage_t stage;
    unsigned done, total;
    bool final, success;
    char message[128], outcome[96];
} update_t;

typedef struct {
    progress_view_t view;
    int fd;
    FILE *log;
} worker_t;

static Display *display;
static Window window;
static GC gc;
static Atom wm_delete;
static device_t *inventory;
static int count, selected;
static install_profile_t profile;
static bool desktop, hidden;
static char path[40], input[80];
static enum { SELECT, CHECKING, CONFIRM, INSTALLING, FAILED, VERIFIED } page;
static update_t update;
static pid_t child;
static int channel = -1;

static void publish(worker_t *w, const update_t *u) {
    if (w->log) {
        fprintf(w->log, "%s %s %s\n", path, u->message, u->outcome);
        fflush(w->log);
    }
    if (w->fd < 0) return;
    ssize_t n;
    do n = write(w->fd, u, sizeof(*u)); while (n < 0 && errno == EINTR);
    if (n != sizeof(*u)) {
        close(w->fd);
        w->fd = -1;
    }
}

static void progress(void *context, const install_result_t *r, uint64_t bytes, unsigned done, unsigned total) {
    (void)bytes;
    worker_t *w = context;
    if (r->stage != STAGE_COPY && r->stage != STAGE_VERIFY) total = 0;
    if (!install_progress_due(&w->view, r->stage, done, total)) return;
    update_t u = {.stage = r->stage, .done = done, .total = total};
    snprintf(u.message, sizeof(u.message), "%s", install_stage_name(r->stage));
    if (total) snprintf(u.outcome, sizeof(u.outcome), "%u/%u manifest entries", done, total);
    publish(w, &u);
}

static void worker(int fd, bool write_disk) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    close(ConnectionNumber(display));
    worker_t w = {.fd = fd, .log = fopen(LOG_PATH, "a")};
    update_t u = {.final = true};
    if (!w.log) {
        strcpy(u.message, "Request failed: cannot open " LOG_PATH);
        strcpy(u.outcome, "Disk unchanged. Cleanup not needed.");
        publish(&w, &u);
        _exit(1);
    }
    install_request_t request = {.mode = write_disk ? INSTALL_UEFI : INSTALL_PREFLIGHT,
        .disk = path, .confirm_erase = write_disk ? input : NULL, .profile = profile};
    install_result_t r = install_run_checked(&request, progress, &w, inventory, count);
    u.stage = r.stage;
    u.success = !r.error && (!write_disk || r.state == DISK_INSTALL_VERIFIED);
    if (u.success) {
        if (write_disk) strcpy(u.message, "Installation verified");
        else snprintf(u.message, sizeof(u.message), "Preflight passed: GPT / %lu MiB FAT32 ESP / %lu MiB Ext2 root",
                      (unsigned long)((r.plan.root_start - r.plan.esp_start) * r.plan.sector / 1048576),
                      (unsigned long)((r.plan.root_end - r.plan.root_start) * r.plan.sector / 1048576));
    } else {
        const char *reason = r.error == INSTALL_CHANGED ? "inventory changed; select again" :
            r.error == INSTALL_EXISTING_NODES ? "fresh disk required" :
            r.detail ? r.detail : "installation incomplete";
        snprintf(u.message, sizeof(u.message), "Failed at %s (%d): %.56s", install_stage_name(r.stage), r.error, reason);
    }
    snprintf(u.outcome, sizeof(u.outcome), "%s Cleanup: %s.",
             r.state == DISK_UNCHANGED ? "Disk unchanged." : u.success ? "Disk installed." : "Disk may be partially modified.",
             r.cleanup == CLEANUP_FAILED ? "FAILED" : r.cleanup == CLEANUP_OK ? "OK" : "not needed");
    publish(&w, &u);
    fclose(w.log);
    _exit(u.success ? 0 : 1);
}

static void refuse(const char *message) {
    page = FAILED;
    update = (update_t){0};
    snprintf(update.message, sizeof(update.message), "Request failed: %s", message);
    strcpy(update.outcome, "Disk unchanged. Cleanup not needed.");
    fprintf(stderr, "%s\n", update.message);
}

static void start(bool write_disk) {
    int ends[2];
    if (pipe(ends)) return refuse("cannot create worker pipe");
    child = fork();
    if (!child) {
        close(ends[0]);
        worker(ends[1], write_disk);
    }
    close(ends[1]);
    if (child < 0) {
        close(ends[0]);
        return refuse("cannot start worker");
    }
    channel = ends[0];
    page = write_disk ? INSTALLING : CHECKING;
    update = (update_t){.message = "Starting worker"};
}

static void receive_update(void) {
    static update_t next;
    static size_t used;
    ssize_t n = read(channel, (char *)&next + used, sizeof(next) - used);
    if (n < 0 && errno == EINTR) return;
    if (n > 0) {
        used += n;
        if (used < sizeof(next)) return;
        used = 0;
        update = next;
        fprintf(stderr, "GUI %s %s\n", update.message, update.outcome);
        if (!update.final) return;
    }
    close(channel);
    channel = -1;
    int status;
    pid_t pid;
    do pid = waitpid(child, &status, 0); while (pid < 0 && errno == EINTR);
    if (!update.final || (update.success && (pid != child || !WIFEXITED(status) || WEXITSTATUS(status)))) {
        update.success = false;
        update.total = 0;
        snprintf(update.message, sizeof(update.message), "Worker lost at %s", install_stage_name(update.stage));
        strcpy(update.outcome, page == INSTALLING ? "Disk may be partially modified. Cleanup unknown." :
                                                   "Disk unchanged. Cleanup unknown.");
    }
    if (!update.success) page = FAILED;
    else page = page == CHECKING ? CONFIRM : VERIFIED;
    if (page == CONFIRM) fprintf(stderr, "GUI confirm %s\n", path);
}

static void text(int y, const char *s) {
    XDrawString(display, window, gc, 26, y, s, (int)strlen(s));
}

static void draw(void) {
    char line[160];
    XClearWindow(display, window);
    text(32, "SzpontOS  /  UEFI installation");
    if (count > 0 && selected >= 0) {
        device_t *d = &inventory[selected];
        snprintf(line, sizeof(line), "%s   %lu MiB   %s   %s", path, (unsigned long)(d->size / 2048), d->model, d->table);
        text(68, line);
        text(92, profile == PROFILE_DESKTOP ? "Profile: Desktop (Xorg and SzpontDesktop)" : "Profile: CLI");
    }
    if (page == SELECT) {
        text(140, "Up / Down: select whole disk     Tab: change profile");
        text(172, "Enter: preview installation (read only)");
    } else if (page == CONFIRM) {
        text(130, update.message);
        snprintf(line, sizeof(line), "ALL DATA ON %s WILL BE ERASED. Type %s exactly:", path, path);
        text(164, line);
        snprintf(line, sizeof(line), "> %s_", input);
        text(198, line);
        text(232, "Enter: erase and install");
    } else {
        text(130, page == INSTALLING ? "Installing - do not power off" : page == CHECKING ? "Read-only preview" :
                  page == VERIFIED ? "Success - remove the ISO after power off and boot via UEFI" : "Installation failed");
        text(164, update.message);
        text(192, update.outcome);
        if (update.total && !update.final) {
            XDrawRectangle(display, window, gc, 26, 211, 560, 12);
            XFillRectangle(display, window, gc, 26, 211, (uint64_t)560 * update.done / update.total, 12);
        }
        text(252, "Log: " LOG_PATH);
    }
    text(288, page == INSTALLING ? "Close / Esc: hide window and continue installation" :
              page == VERIFIED || page == FAILED ? "Esc: close" : "Esc: cancel");
    XFlush(display);
}

static void select_disk(int direction) {
    for (int i = 0; i < count; i++) {
        selected = (selected + direction + count) % count;
        if (!inventory[selected].is_partition) {
            snprintf(path, sizeof(path), "/dev/%s", inventory[selected].name);
            return;
        }
    }
    selected = -1;
    refuse("no whole disks available");
}

static void handle(XEvent *event) {
    if (event->type == MapNotify) {
        XSetInputFocus(display, window, RevertToParent, CurrentTime);
        fprintf(stderr, "GUI ready %s\n", path);
        return;
    }
    KeySym key;
    char buf[16];
    int n = 0;
    if (event->type == KeyPress) {
        if (event->xkey.send_event) return;
        n = XLookupString(&event->xkey, buf, sizeof(buf), &key, NULL);
    } else if (event->type == ClientMessage && (Atom)event->xclient.data.l[0] == wm_delete) key = XK_Escape;
    else return;
    if (key == XK_Escape || (key == XK_F4 && (event->xkey.state & Mod1Mask))) {
        hidden = true;
        XUnmapWindow(display, window);
        XFlush(display);
        fprintf(stderr, "GUI closed%s\n", page == INSTALLING ? "; installation continues" : "");
    } else if (page == SELECT) {
        if (key == XK_Up || key == XK_Down) select_disk(key == XK_Up ? -1 : 1);
        if (key == XK_Tab && desktop) profile = profile == PROFILE_CLI ? PROFILE_DESKTOP : PROFILE_CLI;
        if (key == XK_Return) start(false);
    } else if (page == CONFIRM) {
        size_t len = strlen(input);
        if (key == XK_Return) {
            if (strcmp(path, input)) refuse("confirmation did not match");
            else start(true);
        } else if (key == XK_BackSpace) {
            if (len) input[len - 1] = 0;
        } else if (n > 0) {
            if (n != 1 || buf[0] < ' ' || buf[0] > '~' || len + 1 >= sizeof(input)) refuse("invalid confirmation");
            else input[len] = buf[0];
        }
    }
}

int main(void) {
    if (geteuid()) { fputs("szpontinstall-gui requires root\n", stderr); return 1; }
    display = XOpenDisplay(NULL);
    if (!display) display = XOpenDisplay(":0");
    if (!display) { fputs("Cannot open X display\n", stderr); return 1; }
    int screen = DefaultScreen(display);
    window = XCreateSimpleWindow(display, RootWindow(display, screen), 40, 60, 780, 320, 1,
                                 BlackPixel(display, screen), WhitePixel(display, screen));
    gc = DefaultGC(display, screen);
    XStoreName(display, window, "SzpontOS Installer");
    XSelectInput(display, window, ExposureMask | KeyPressMask | StructureNotifyMask);
    wm_delete = XInternAtom(display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(display, window, &wm_delete, 1);
    desktop = install_desktop_available();
    profile = desktop ? PROFILE_DESKTOP : PROFILE_CLI;
    count = install_enumerate(&inventory, NULL);
    selected = -1;
    select_disk(1);
    XMapRaised(display, window);
    while (!hidden || channel >= 0) {
        while (!hidden && XPending(display)) {
            XEvent event;
            XNextEvent(display, &event);
            handle(&event);
            if (!hidden) draw();
        }
        if (hidden && channel < 0) break;
        /* Keep draining and reaping even after WM_DELETE_WINDOW. The worker
         * also owns its log and survives a lost X connection or broken pipe. */
        /* SzpontOS reports POLLNVAL for negative descriptors. */
        struct pollfd fds[] = {{ConnectionNumber(display), POLLIN, 0}, {channel, POLLIN, 0}};
        if (poll(fds + hidden, 1 + (channel >= 0) - hidden, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (channel >= 0 && fds[1].revents) {
            receive_update();
            if (!hidden) draw();
        }
    }
    XCloseDisplay(display);
    free(inventory);
    return page == VERIFIED ? 0 : 1;
}
