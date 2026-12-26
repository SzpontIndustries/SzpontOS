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
#include <libdrm/virtgpu_drm.h>
#include <time.h>
#include <xcb/xcb.h>
#include "../lib/libszpontinstall/install_session.h"
#include "../lib/libszpontsession/login_session.h"
#include "../lib/libszpontaccounts/account_lock.h"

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

static int stop_child(pid_t pid) {
    int status;
    if (pid <= 1) return -1;
    kill(pid, SIGTERM);
    for (int i = 0; i < 20; ++i) {
        pid_t done = waitpid(pid, &status, WNOHANG);
        if (done == pid) return status;
        if (done < 0 && errno == ECHILD) return -1;
        usleep(25000);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == ECHILD) return -1;
        usleep(25000);
    }
    return status;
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
    printf("\033[2J\033[H\033[?25h[startx] %sReturning to TTY.\n", status ? "" : "X11 session ended cleanly. ");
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
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

static bool display_free(void) {
    int fd = connect_display();
    if (fd < 0) return errno == ECONNREFUSED || errno == ENOENT;
    close(fd);
    return false;
}

static bool server_peer(int fd) {
    struct ucred peer;
    socklen_t size = sizeof(peer);
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) && size == sizeof(peer) &&
           peer.pid == g_server_pid && peer.uid == geteuid();
}

enum startup { READY, RETRY, FAILED, UNSAFE = SESSION_DISPLAY_UNSAFE };

/* Xorg can enable local access if it cannot load -auth. Require an explicit
 * SetupFailed without credentials. Pin the second socket to the same child
 * before allowing libxcb to transmit the private cookie. */
static int probe_display(void) {
    int fd;
    while ((fd = connect_display()) < 0) {
        if (errno != ECONNREFUSED && errno != ENOENT) return UNSAFE;
        usleep(50000);
    }
    const unsigned char setup[12] = {'l', 0, 11};
    unsigned char reply[8];
    if (!server_peer(fd)) return UNSAFE;
    if (write(fd, setup, sizeof(setup)) != sizeof(setup)) return FAILED;
    for (size_t used = 0; used < sizeof(reply);) {
        ssize_t n = read(fd, reply + used, sizeof(reply) - used);
        if (n <= 0) return FAILED;
        used += n;
    }
    close(fd);
    if (reply[0] != 0 || reply[2] != 11 || reply[3]) return UNSAFE;
    xauth_record_t record;
    if (read_authority(authority, geteuid(), getegid(), &record)) return UNSAFE;
    fd = connect_display();
    if (fd < 0) return FAILED;
    if (!server_peer(fd)) return UNSAFE;
    xcb_auth_info_t auth = {18, "MIT-MAGIC-COOKIE-1", 16, (char *)record.bytes + record.length - 16};
    xcb_connection_t *conn = xcb_connect_to_fd(fd, &auth);
    bool ok = conn && !xcb_connection_has_error(conn) && xcb_get_setup(conn)->roots_len;
    if (conn) xcb_disconnect(conn);
    return ok ? READY : UNSAFE;
}

static enum startup server_state(void) {
    pid_t done = waitpid(g_server_pid, NULL, WNOHANG);
    if (!done) return READY;
    if (done > 0 || errno == ECHILD) g_server_pid = -1;
    return done > 0 ? RETRY : FAILED;
}

static enum startup await_display(void) {
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start)) return FAILED;
    pid_t probe = fork();
    if (probe < 0) return FAILED;
    if (!probe) {
        signal(SIGTERM, SIG_DFL);
        signal(SIGPIPE, SIG_IGN);
        _exit(probe_display());
    }
    enum startup result = FAILED;
    while (!stopping) {
        int status;
        pid_t done = waitpid(probe, &status, WNOHANG);
        if (done == probe) {
            if (!WIFEXITED(status) || WEXITSTATUS(status) == UNSAFE) return UNSAFE;
            result = server_state();
            if (result == READY && WEXITSTATUS(status) != READY) return UNSAFE;
            return result;
        }
        if (done < 0 && errno == ECHILD) return FAILED;
        result = server_state();
        if (result != READY) break;
        if (clock_gettime(CLOCK_MONOTONIC, &now)) { result = FAILED; break; }
        if (now.tv_sec - start.tv_sec >= 15 + (now.tv_nsec < start.tv_nsec)) {
            result = RETRY;
            break;
        }
        usleep(50000);
    }
    int status = stop_child(probe);
    if (status < 0 || (WIFEXITED(status) && WEXITSTATUS(status) == UNSAFE)) return UNSAFE;
    return stopping ? FAILED : result;
}

enum gpu { GPU_OTHER, GPU_I915, GPU_VIRGL };
enum profile { VIRGL, CROCUS, SHADOW };

static enum gpu detect_gpu(void) {
    int fd = open("/dev/dri/card0", O_RDWR);
    if (fd < 0) return GPU_OTHER;
    char name[64] = {0};
    struct drm_version version = {.name_len = sizeof(name) - 1, .name = name};
    enum gpu gpu = GPU_OTHER;
    if (!ioctl(fd, DRM_IOCTL_VERSION, &version)) {
        if (!strcmp(name, "i915")) gpu = GPU_I915;
        if (!strcmp(name, "virtio_gpu")) {
            uint64_t features = 0;
            struct drm_virtgpu_getparam param = {
                .param = VIRTGPU_PARAM_3D_FEATURES, .value = (uintptr_t)&features
            };
            if (!ioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &param) && features == 1) gpu = GPU_VIRGL;
        }
    }
    close(fd);
    return gpu;
}

static enum profile initial_profile(void) {
    const char *sw = getenv("XORG_SW"), *glamor = getenv("XORG_GLAMOR");
    if (sw && !strcmp(sw, "1")) {
        puts("[startx] Forced software fallback via XORG_SW=1 (xorg-sw.conf)");
        return SHADOW;
    }
    enum gpu gpu = detect_gpu();
    if (gpu == GPU_VIRGL) return VIRGL;
    if (gpu == GPU_I915 && glamor && !strcmp(glamor, "1")) return CROCUS;
    return SHADOW;
}

static int configure_mesa(enum profile profile) {
    if (unsetenv("CROCUS_GEN8") || unsetenv("GALLIUM_DRIVER") ||
        unsetenv("LIBGL_ALWAYS_SOFTWARE") || unsetenv("MESA_LOADER_DRIVER_OVERRIDE")) return -1;
    if (profile == SHADOW)
        return setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1) || setenv("GALLIUM_DRIVER", "softpipe", 1);
    if (profile == CROCUS && setenv("CROCUS_GEN8", "1", 1)) return -1;
    return setenv("MESA_LOADER_DRIVER_OVERRIDE", profile == VIRGL ? "virtio_gpu" : "crocus", 1);
}

static enum startup launch_server(const char *bin, const char *display, enum profile profile) {
    const char *config = profile == SHADOW ? "/etc/X11/xorg-sw.conf" : "/etc/X11/xorg.conf";
    if (!display_free()) {
        fprintf(stderr, "[startx] Display %s occupied or inaccessible.\n", display);
        return UNSAFE;
    }
    if (access(config, R_OK)) {
        perror(config);
        return RETRY;
    }
    if (configure_mesa(profile)) {
        perror("[startx] Mesa environment");
        return FAILED;
    }
    printf("[startx] Starting X11 Server: %s %s: %s (%s)\n", bin, display,
           profile == SHADOW ? "ShadowFB/softpipe" : profile == VIRGL ? "Virgl" : "Crocus", config);
    if (stopping) return FAILED;
    g_server_pid = fork();
    if (g_server_pid < 0) {
        perror("[startx] Failed to fork X server");
        return FAILED;
    }
    if (!g_server_pid) {
        extern char **environ;
        char *args[] = {(char *)bin, (char *)display, "-config", (char *)config,
                        "-auth", authority, "-nolisten", "tcp", "-noreset", NULL};
        if (stopping) _exit(1);
        execve(bin, args, environ);
        perror("[startx] Failed to execute X server");
        _exit(1);
    }
    return await_display();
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

    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTERM, request_stop);
    signal(SIGHUP, request_stop);
    if (prepare_authority(argc == 1)) {
        perror("[startx] Cannot create private Xauthority");
        return finish(SESSION_DISPLAY_UNSAFE);
    }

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

    enum profile profile = initial_profile();
    for (;;) {
        if (stopping) return finish(argc == 1 ? 0 : 1);
        enum startup result = launch_server(server_bin, display, profile);
        if (stopping) return finish(argc == 1 ? 0 : 1);
        if (result == READY) break;
        if (result == UNSAFE) {
            fputs("[startx] Cannot verify X server identity or authorization.\n", stderr);
            return finish(SESSION_DISPLAY_UNSAFE);
        }
        if (result != RETRY || profile == SHADOW) {
            fputs("[startx] X server initialization failed.\n", stderr);
            return finish(1);
        }
        stop_child(g_server_pid);
        g_server_pid = -1;
        fputs("[startx] Acceleration failed or timed out; trying ShadowFB once.\n", stderr);
        profile = SHADOW;
    }

    printf(COLOR_YELLOW "[startx] Starting graphical session: Szpont Experience (%s)" COLOR_RESET "\n", client_bin);
    if (stopping) return finish(argc == 1 ? 0 : 1);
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
        if (stopping) _exit(1);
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
    return finish(stopping && argc == 1 ? 0 : 1);
}
