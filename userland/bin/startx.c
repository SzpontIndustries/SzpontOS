/*
 * SzpontOS — startx (X11 Graphical Session Launcher)
 * (C) Copyright by Szpont Industries. All rights reserved.
 *
 * One Xorg and one private authority per graphical session.
 */

#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <xcb/xcb.h>
#include "../install_session.h"
#include "../login_session.h"
#include "../account_lock.h"

#define COLOR_RESET   "\033[0m"
#define COLOR_BOLD    "\033[1m"
#define COLOR_RED     "\033[31m"
#define COLOR_GREEN   "\033[32m"
#define COLOR_YELLOW  "\033[33m"
#define COLOR_BLUE    "\033[34m"
#define COLOR_MAGENTA "\033[35m"
#define COLOR_CYAN    "\033[36m"

static pid_t g_server_pid = -1;
static pid_t g_client_pid = -1;
static session_parent_t standalone;
static bool supervised;
static char auth_dir[192], authority[208];
static ino_t auth_inode;
static char g_sock_path[128] = "/tmp/.X11-unix/X0";

static volatile sig_atomic_t stopping;

static void request_stop(int sig) {
    stopping = sig;
}

static void stop_child(pid_t pid) {
    if (pid <= 1) return;
    kill(pid, SIGTERM);
    for (int i = 0; i < 20; ++i) {
        pid_t done = waitpid(pid, NULL, WNOHANG);
        if (done == pid || (done < 0 && errno == ECHILD)) return;
        usleep(25000);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno != ECHILD) usleep(25000);
}

static int finish(int status) {
    stop_child(g_client_pid);
    stop_child(g_server_pid);
    if (supervised) {
        while (prctl(PR_SZPONT_DRAIN, 0UL, 0UL, 0UL, 0UL)) {
            perror("[startx] Draining graphical processes");
            sleep(1);
        }
    }
    if (auth_inode && !check_runtime(auth_dir, geteuid(), getegid(), &auth_inode)) {
        unlink(authority);
        rmdir(auth_dir);
    }
    /* Managed terminals return to PID 1 for whole-scope revocation. A live
     * shell must only revoke the nested login, never its own terminal. */
    if (standalone.inode) {
        int result;
        while ((result = cleanup_batch(&standalone, true, true)) != 0) {
            if (result < 0) {
                perror("[startx] Retrying session cleanup");
                sleep(1);
            }
        }
    }
    printf("\033[2J\033[H\033[?25h[startx] Returning to TTY.\n");
    return status;
}

static int prepare_authority(bool greeter) {
    session_parent_t parent;
    uid_t uid = geteuid();
    gid_t gid = getegid();
    if (!uid) {
        if (greeter && getenv(SESSION_PARENT)) {
            if (session_parent(&parent)) return -1;
        } else {
            char identity[32];
            if (create_session_parent(&standalone)) return -1;
            snprintf(identity, sizeof(identity), "%lu", (unsigned long)standalone.inode);
            if (setenv(SESSION_PARENT, standalone.path, 1) || setenv(SESSION_INODE, identity, 1)) return -1;
            parent = standalone;
        }
        snprintf(auth_dir, sizeof(auth_dir), "%s/x11", parent.path);
    } else {
        const char *runtime = getenv("XDG_RUNTIME_DIR");
        ino_t inode = 0;
        if (greeter || !runtime || runtime[0] != '/' || check_runtime(runtime, uid, gid, &inode) ||
            snprintf(auth_dir, sizeof(auth_dir), "%s/x11-%d", runtime, getpid()) >= (int)sizeof(auth_dir)) return -1;
    }
    if (!greeter || standalone.inode) {
        if (prctl(PR_SZPONT_SUPERVISE, 0UL, 0UL, 0UL, 0UL)) return -1;
        supervised = true;
    }
    xauth_record_t record;
    snprintf(authority, sizeof(authority), "%s" XAUTH_FILE, auth_dir);
    if (authority_header(&record) || getentropy(record.bytes + record.length - 16, 16) || mkdir(auth_dir, 0700) ||
        check_runtime(auth_dir, uid, gid, &auth_inode) || publish_authority(authority, &record, uid, gid) ||
        setenv("XAUTHORITY", authority, 1) || setenv("DISPLAY", ":0", 1)) return -1;
    return 0;
}

static int connect_display(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, g_sock_path);

    int res = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (!res) return fd;
    close(fd);
    return -1;
}

/* Xorg can enable local access if it cannot load -auth. Require an explicit
 * SetupFailed without credentials, then a full setup via libxcb/libXau. */
static int probe_display(void) {
    int fd;
    while ((fd = connect_display()) < 0) usleep(50000);
    struct ucred peer;
    socklen_t size = sizeof(peer);
    const unsigned char setup[12] = {'l', 0, 11};
    unsigned char reply[8];
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) || size != sizeof(peer) ||
        peer.pid != g_server_pid || peer.uid != geteuid() || write(fd, setup, sizeof(setup)) != sizeof(setup)) return 1;
    for (size_t used = 0; used < sizeof(reply);) {
        ssize_t n = read(fd, reply + used, sizeof(reply) - used);
        if (n <= 0) return 1;
        used += n;
    }
    close(fd);
    if (reply[0] != 0 || reply[2] != 11) return 1;
    xcb_connection_t *conn = xcb_connect(":0", NULL);
    bool ok = conn && !xcb_connection_has_error(conn) && xcb_get_setup(conn)->roots_len;
    if (conn) xcb_disconnect(conn);
    return ok ? 0 : 1;
}

static bool await_display(void) {
    pid_t probe = fork();
    if (probe < 0) return false;
    if (!probe) {
        signal(SIGTERM, SIG_DFL);
        _exit(probe_display());
    }
    for (int i = 0; i < 300 && !stopping; ++i) {
        int status;
        if (waitpid(g_server_pid, NULL, WNOHANG) == g_server_pid) {
            g_server_pid = -1;
            break;
        }
        if (waitpid(probe, &status, WNOHANG) == probe) return WIFEXITED(status) && !WEXITSTATUS(status);
        usleep(50000);
    }
    stop_child(probe);
    return false;
}

static void print_banner(void) {
    printf(COLOR_CYAN "========================================================\n" COLOR_RESET);
    printf(COLOR_BOLD "  SzpontOS startx — Szpont Experience Session Launcher\n" COLOR_RESET);
    printf("  (C) Copyright by Szpont Industries. All rights reserved.\n");
    printf(COLOR_CYAN "========================================================\n" COLOR_RESET);
}

int main(int argc, char *argv[]) {
    if (argc == 1) {
        session_parent_t parent;
        int lock = account_lock(LOCK_SH);
        if (geteuid() || lock < 0 || ((getenv(SESSION_PARENT) || getenv(SESSION_INODE)) && session_parent(&parent))) {
            if (lock >= 0) close(lock);
            fputs("[startx] Login database or session parent unavailable\n", stderr);
            return 1;
        }
        close(lock);
    }
    if (load_session_settings()) return 1;
    print_banner();

    const char *display = ":0";
    const char *server_bin = "/usr/bin/Xorg";
    struct stat st;
    if (lstat(server_bin, &st) || !S_ISREG(st.st_mode) || access(server_bin, X_OK)) {
        fputs("[startx] Xorg unavailable\n", stderr);
        return 1;
    }

    const char *client_bin = "/usr/bin/szpontlogin";
    if (argc == 1 && access(client_bin, X_OK)) {
        client_bin = "/bin/szpontlogin";
        if (access(client_bin, X_OK)) {
            perror("[startx] Login manager unavailable");
            return 1;
        }
    }
    char *client_args[16];
    int client_argc = 0;

    if (argc > 1) {
        client_bin = argv[1];
        client_args[client_argc++] = argv[1];
        for (int i = 2; i < argc && client_argc < 14; i++) {
            client_args[client_argc++] = argv[i];
        }
    } else {
        client_args[client_argc++] = (char *)client_bin;
        client_args[client_argc++] = (char *)display;
    }
    client_args[client_argc] = NULL;

    /* Ensure socket directory and log directory exist */
    mkdir("/tmp", 0777);
    mkdir("/tmp/.X11-unix", 0777);
    mkdir("/var", 0755);
    mkdir("/var/log", 0755);

    /* Do not attach a second login manager to an existing display. */
    int existing = connect_display();
    if (existing >= 0) {
        close(existing);
        fprintf(stderr, "[startx] An X11 server is already running on %s.\n", display);
        return 1;
    }

    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTERM, request_stop);
    signal(SIGHUP, request_stop);
    if (prepare_authority(argc == 1)) {
        perror("[startx] Cannot create private Xauthority");
        return finish(1);
    }

    /* Detect DRM driver to pick hardware accelerated or software fallback config */
    const char *config_path = "/etc/X11/xorg-sw.conf";
    int drm_fd = open("/dev/dri/card0", O_RDWR);
    if (drm_fd >= 0) {
        struct {
            int version_major;
            int version_minor;
            int version_patchlevel;
            size_t name_len;
            char *name;
            size_t date_len;
            char *date;
            size_t desc_len;
            char *desc;
        } ver;
        char name_buf[64] = {0};
        memset(&ver, 0, sizeof(ver));
        ver.name = name_buf;
        ver.name_len = sizeof(name_buf) - 1;
        int hardware_accel = 0;
        if (ioctl(drm_fd, 0xc0406400, &ver) == 0) {
            if (strcmp(name_buf, "i915") == 0) {
                if (getenv("XORG_GLAMOR") != NULL && strcmp(getenv("XORG_GLAMOR"), "1") == 0) {
                    hardware_accel = 1;
                    setenv("CROCUS_GEN8", "1", 1);
                    setenv("MESA_LOADER_DRIVER_OVERRIDE", "crocus", 1);
                    printf(COLOR_GREEN "[startx] Detected Intel GPU ('%s') -> glamor enabled via XORG_GLAMOR=1" COLOR_RESET "\n",
                           name_buf);
                } else {
                    /* Safe linear GOP/KMS ShadowFB scanout avoids Gen9/glamor freezes on laptops */
                    hardware_accel = 0;
                    unsetenv("CROCUS_GEN8");
                    unsetenv("MESA_LOADER_DRIVER_OVERRIDE");
                    printf(COLOR_GREEN "[startx] Detected Intel GPU ('%s') -> KMS ShadowFB scanout enabled" COLOR_RESET "\n",
                           name_buf);
                }
            } else if (strcmp(name_buf, "virtio_gpu") == 0) {
                /* Check if host actually supports Virgl 3D hardware acceleration */
                struct {
                    uint64_t param;
                    uint64_t value;
                } gp;
                uint64_t val = 0;
                memset(&gp, 0, sizeof(gp));
                gp.param = 1; /* VIRTGPU_PARAM_3D_FEATURES */
                gp.value = (uint64_t)(uintptr_t)&val;
                if (ioctl(drm_fd, 0xc0106443, &gp) == 0 && val == 1) {
                    hardware_accel = 1;
                    unsetenv("CROCUS_GEN8");
                    setenv("MESA_LOADER_DRIVER_OVERRIDE", "virtio_gpu", 1);
                    printf(COLOR_GREEN "[startx] Detected VirtIO 3D GPU ('%s') -> 3D hardware acceleration enabled (virgl)" COLOR_RESET "\n",
                           name_buf);
                } else {
                    hardware_accel = 1;
                    unsetenv("CROCUS_GEN8");
                    setenv("MESA_LOADER_DRIVER_OVERRIDE", "kms_swrast", 1);
                    printf(COLOR_CYAN "[startx] Detected 2D VirtIO GPU -> using software 3D fallback" COLOR_RESET "\n");
                }
            } else if (strcmp(name_buf, "szpont-drm") == 0) {
                hardware_accel = 1;
                setenv("MESA_LOADER_DRIVER_OVERRIDE", "kms_swrast", 1);
            } else {
                hardware_accel = 0;
                unsetenv("CROCUS_GEN8");
                unsetenv("MESA_LOADER_DRIVER_OVERRIDE");
            }

            if (getenv("XORG_SW") != NULL && strcmp(getenv("XORG_SW"), "1") == 0) {
                hardware_accel = 0;
                unsetenv("MESA_LOADER_DRIVER_OVERRIDE");
                printf(COLOR_YELLOW "[startx] Forced software fallback via XORG_SW=1 (xorg-sw.conf)" COLOR_RESET "\n");
            }

            if (hardware_accel) {
                if (access("/etc/X11/xorg.conf", R_OK) == 0) {
                    config_path = "/etc/X11/xorg.conf";
                } else if (access("/etc/X11/xorg-sw.conf", R_OK) == 0) {
                    config_path = "/etc/X11/xorg-sw.conf";
                }
                printf(COLOR_GREEN "[startx] Using DRM/KMS Xorg config: %s" COLOR_RESET "\n", config_path);
            } else {
                if (access("/etc/X11/xorg-sw.conf", R_OK) == 0) {
                    config_path = "/etc/X11/xorg-sw.conf";
                } else if (access("/etc/X11/xorg.conf", R_OK) == 0) {
                    config_path = "/etc/X11/xorg.conf";
                }
                printf(COLOR_CYAN "[startx] Using software fallback Xorg config: %s (ShadowFB)" COLOR_RESET "\n", config_path);
            }
        }
        close(drm_fd);
    }

    /* 1. Launch X Server */
    printf(COLOR_YELLOW "[startx] Starting X11 Server: %s %s..." COLOR_RESET "\n", server_bin, display);
    g_server_pid = fork();
    if (g_server_pid < 0) {
        perror("[startx] Failed to fork X server");
        return finish(1);
    }

    if (g_server_pid == 0) {
        /* Child: Exec X Server */
        extern char **environ;
        char *server_argv[] = {(char *)server_bin, (char *)display, "-config", (char *)config_path,
                               "-auth", authority, "-nolisten", "tcp", "-noreset", NULL};
        execve(server_bin, server_argv, environ);
        perror("[startx] Failed to execute X server");
        _exit(1);
    }

    /* Bound both setup exchanges, even if a server stalls mid-handshake. */
    printf("[startx] Waiting for X server on display %s...\n", display);
    if (!await_display() || stopping) {
        fputs("[startx] X server authorization check failed.\n", stderr);
        return finish(1);
    }

    printf(COLOR_GREEN "[startx] X server ready! Setting DISPLAY=%s" COLOR_RESET "\n", display);
    setenv("TERM", "xterm-256color", 0);
    setenv("COLORTERM", "truecolor", 0);
    setenv("PATH", "/bin:/usr/bin:/usr/tbin:/usr/local/bin:/sbin:/usr/sbin", 0);
    setenv("XDG_SESSION_TYPE", "x11", 0);
    setenv("XDG_CURRENT_DESKTOP", "SzpontOS", 0);
    if (argc == 1) unsetenv("XDG_RUNTIME_DIR");
    setenv("USER", "root", 0);
    setenv("HOME", "/root", 0);
    setenv("SHELL", "/bin/sh", 0);
    setenv("WINDOWPATH", "1", 0);

    /* 3. Launch Graphical Client */
    printf(COLOR_YELLOW "[startx] Starting graphical session: Szpont Experience (%s)" COLOR_RESET "\n", client_bin);
    g_client_pid = fork();
    if (g_client_pid < 0) {
        perror("[startx] Failed to fork client");
        return finish(1);
    }

    if (g_client_pid == 0) {
        /* Child: Exec client with separate process group */
        setpgid(0, 0);
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        extern char **environ;
        execve(client_bin, client_args, environ);
        perror("[startx] Failed to execute client");
        _exit(1);
    }
    setpgid(g_client_pid, g_client_pid);

    /* PID 1 drains the terminal scope before creating another display. */
    while (!stopping) {
        int status;
        pid_t done = waitpid(-1, &status, 0);
        if (done < 0 && errno == EINTR) continue;
        if (done < 0) break;
        if (done == g_server_pid) {
            g_server_pid = -1;
            fputs("[startx] X server exited unexpectedly.\n", stderr);
            return finish(1);
        }
        if (done == g_client_pid) {
            g_client_pid = -1;
            if (argc == 1) {
                int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                if (code == SESSION_TEXT_CONSOLE) return finish(0);
                if (code != SESSION_ROTATE && code != INSTALL_SESSION_START) return finish(1);
                finish(code);
                if (!standalone.inode) return code;
                unsetenv(SESSION_PARENT);
                unsetenv(SESSION_INODE);
                if (setenv(SESSION_RESUME, code == INSTALL_SESSION_START ? "install" : "login", 1)) return 1;
                execl("/usr/bin/startx", "startx", (char *)NULL);
                return 1;
            }
            return finish(WIFEXITED(status) ? WEXITSTATUS(status) : 1);
        }
    }
    return finish(1);
}
