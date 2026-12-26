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
#include <dlfcn.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <SzpontSession/install_session.h>
#include <SzpontSession/login_session.h>
#include <SzpontAccounts/account_lock.h>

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
    printf("\033[2J\033[H\033[?25h[startx] %s\n", status ? "X11 session ended." : "X11 session ended cleanly. Returning to TTY.");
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

enum startup { READY, RETRY, FAILED, RENDER_FAILED, UNSAFE = SESSION_DISPLAY_UNSAFE };
enum profile { VIRGL, CROCUS, SHADOW };

/* Only the child loads Mesa. Publish progress before entering driver code so
 * even a crash or a stuck ioctl leaves a useful diagnostic in the parent. */
enum stage { AUTH, LOAD, INIT, CONFIG, WINDOW, CONTEXT, RENDERER, DRAW, READBACK, SWAP, CLEANUP, COMPLETE };
static const char *const stages[] = {
    "Xauthority", "dlopen/dlsym", "eglInitialize", "EGL config", "X11 window",
    "EGL surface/context", "GL_RENDERER", "clear", "glReadPixels", "eglSwapBuffers", "cleanup", "exit"
};

static void progress(int fd, unsigned char stage) {
    ssize_t n;
    do n = write(fd, &stage, 1); while (n < 0 && errno == EINTR);
    if (n != 1) _exit(FAILED);
}

static bool x_success(xcb_connection_t *conn, xcb_void_cookie_t request) {
    xcb_generic_error_t *error = xcb_request_check(conn, request);
    if (!error) return !xcb_connection_has_error(conn);
    fprintf(stderr, "[startx] X11 request %u failed: %u\n", error->major_code, error->error_code);
    free(error);
    return false;
}

static int probe_mesa(xcb_connection_t *conn, enum profile profile, int report) {
    progress(report, LOAD);
    void *egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    void *gles = egl ? dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL) : NULL;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    xcb_window_t window = XCB_NONE;
    xcb_colormap_t map = XCB_NONE;
    bool initialized = false, current = false, passed = false;
    if (!egl || !gles) goto load_error;

#define LOAD_FN(lib, name) __typeof__(&name) p_##name = dlsym(lib, #name); \
    if (!p_##name) goto load_error
    LOAD_FN(egl, eglGetPlatformDisplay);
    LOAD_FN(egl, eglInitialize);
    LOAD_FN(egl, eglBindAPI);
    LOAD_FN(egl, eglChooseConfig);
    LOAD_FN(egl, eglGetConfigAttrib);
    LOAD_FN(egl, eglCreatePlatformWindowSurface);
    LOAD_FN(egl, eglCreateContext);
    LOAD_FN(egl, eglMakeCurrent);
    LOAD_FN(egl, eglSwapBuffers);
    LOAD_FN(egl, eglDestroyContext);
    LOAD_FN(egl, eglDestroySurface);
    LOAD_FN(egl, eglTerminate);
    LOAD_FN(egl, eglReleaseThread);
    LOAD_FN(gles, glGetString);
    LOAD_FN(gles, glClearColor);
    LOAD_FN(gles, glClear);
    LOAD_FN(gles, glEnable);
    LOAD_FN(gles, glScissor);
    LOAD_FN(gles, glReadPixels);
    LOAD_FN(gles, glGetError);
#undef LOAD_FN

    /* Mesa's XCB platform accepts the exact peer-checked, authenticated socket. */
    progress(report, INIT);
    display = p_eglGetPlatformDisplay(EGL_PLATFORM_XCB_EXT, conn, NULL);
    if (display == EGL_NO_DISPLAY || !p_eglInitialize(display, NULL, NULL)) goto out;
    initialized = true;
    progress(report, CONFIG);
    const EGLint attrs[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                             EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
    EGLConfig config;
    EGLint count, visual;
    if (!p_eglBindAPI(EGL_OPENGL_ES_API) || !p_eglChooseConfig(display, attrs, &config, 1, &count) ||
        count != 1 || !p_eglGetConfigAttrib(display, config, EGL_NATIVE_VISUAL_ID, &visual) || !visual) goto out;

    progress(report, WINDOW);
    xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
    uint8_t depth = 0;
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(screen); d.rem && !depth; xcb_depth_next(&d)) {
        for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem; xcb_visualtype_next(&v)) {
            if (v.data->visual_id == (xcb_visualid_t)visual) { depth = d.data->depth; break; }
        }
    }
    if (!depth) goto out;
    map = xcb_generate_id(conn);
    if (!x_success(conn, xcb_create_colormap_checked(conn, XCB_COLORMAP_ALLOC_NONE, map, screen->root, visual))) goto out;
    window = xcb_generate_id(conn);
    const uint32_t values[] = {0, 1, map};
    if (!x_success(conn, xcb_create_window_checked(conn, depth, window, screen->root, -16, -16, 16, 16, 0,
            XCB_WINDOW_CLASS_INPUT_OUTPUT, visual, XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_COLORMAP, values)) ||
        !x_success(conn, xcb_map_window_checked(conn, window))) goto out;

    progress(report, CONTEXT);
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    surface = p_eglCreatePlatformWindowSurface(display, config, &window, NULL);
    if (surface == EGL_NO_SURFACE) goto out;
    context = p_eglCreateContext(display, config, EGL_NO_CONTEXT, version);
    if (context == EGL_NO_CONTEXT || !p_eglMakeCurrent(display, surface, surface, context)) goto out;
    current = true;
    progress(report, RENDERER);
    const char *renderer = (const char *)p_glGetString(GL_RENDERER);
    if (!renderer || !*renderer) goto out;
    fprintf(stderr, "[startx] Mesa GL_RENDERER: %s\n", renderer);
    /* Mesa can silently substitute swrast for a failed hardware driver. */
    if (profile != SHADOW && (strcasestr(renderer, "softpipe") || strcasestr(renderer, "llvmpipe") ||
                              strcasestr(renderer, "swrast") || strcasestr(renderer, "software"))) goto out;

    progress(report, DRAW);
    p_glClearColor(1, 0, 0, 1);
    p_glClear(GL_COLOR_BUFFER_BIT);
    p_glEnable(GL_SCISSOR_TEST);
    p_glScissor(8, 0, 8, 16);
    p_glClearColor(0, 1, 0, 1);
    p_glClear(GL_COLOR_BUFFER_BIT);
    if (p_glGetError() != GL_NO_ERROR) goto out;
    progress(report, READBACK);
    GLubyte pixels[8] = {0};
    p_glReadPixels(7, 8, 2, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    if (p_glGetError() != GL_NO_ERROR || pixels[0] != 255 || pixels[1] || pixels[2] ||
        pixels[4] || pixels[5] != 255 || pixels[6]) goto out;
    progress(report, SWAP);
    if (!p_eglSwapBuffers(display, surface) || !x_success(conn, xcb_no_operation_checked(conn))) goto out;
    passed = true;
    progress(report, CLEANUP);
out:
    if (current) p_eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (context != EGL_NO_CONTEXT) p_eglDestroyContext(display, context);
    if (surface != EGL_NO_SURFACE) p_eglDestroySurface(display, surface);
    if (initialized) p_eglTerminate(display);
    p_eglReleaseThread();
    if (window) xcb_destroy_window(conn, window);
    if (map) xcb_free_colormap(conn, map);
    xcb_flush(conn);
    dlclose(gles);
    dlclose(egl);
    return passed ? READY : RETRY;
load_error:
    fprintf(stderr, "[startx] Mesa loader: %s\n", dlerror());
    if (gles) dlclose(gles);
    if (egl) dlclose(egl);
    return RETRY;
}

/* Xorg can enable local access if it cannot load -auth. Require an explicit
 * SetupFailed without credentials. Pin the second socket to the same child
 * before allowing libxcb to transmit the private cookie. */
static int probe_display(enum profile profile, int report, bool render) {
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
    int result = ok ? READY : UNSAFE;
    if (ok && render) result = probe_mesa(conn, profile, report);
    if (conn) xcb_disconnect(conn);
    if (render && result == READY) progress(report, COMPLETE);
    return result;
}

static enum startup server_state(void) {
    pid_t done = waitpid(g_server_pid, NULL, WNOHANG);
    if (!done) return READY;
    if (done > 0 || errno == ECHILD) g_server_pid = -1;
    return done > 0 ? RETRY : FAILED;
}

static int server_lost(enum profile profile) {
    if (stopping) return finish(0);
    fputs("[startx] X server exited unexpectedly after display verification.\n", stderr);
    return finish(profile == SHADOW ? SESSION_SHADOW_LOST : SESSION_ACCEL_LOST);
}

static enum startup await_display(enum profile profile, bool render) {
    struct timespec start, now;
    int report[2];
    if (clock_gettime(CLOCK_MONOTONIC, &start) || pipe2(report, O_NONBLOCK | O_CLOEXEC)) return FAILED;
    pid_t probe = fork();
    if (!probe) {
        close(report[0]);
        signal(SIGTERM, SIG_DFL);
        signal(SIGPIPE, SIG_IGN);
        _exit(probe_display(profile, report[1], render));
    }
    close(report[1]);
    unsigned char stage = AUTH;
    enum startup result = FAILED;
    while (probe > 0 && !stopping) {
        int status;
        pid_t done = waitpid(probe, &status, WNOHANG);
        if (done < 0 && errno == ECHILD) { probe = -1; result = FAILED; break; }
        if (done == probe) probe = -1;
        if (clock_gettime(CLOCK_MONOTONIC, &now)) { result = FAILED; break; }
        unsigned char next;
        while (read(report[0], &next, 1) == 1 && next > stage && next <= COMPLETE) {
            if (stage == AUTH) start = now;
            stage = next;
        }
        if (done > 0) {
            if ((WIFEXITED(status) && WEXITSTATUS(status) == UNSAFE) ||
                (!WIFEXITED(status) && stage == AUTH)) { result = UNSAFE; break; }
            result = server_state();
            if (result == READY && (!WIFEXITED(status) || WEXITSTATUS(status) != READY ||
                                    (render && stage != COMPLETE)))
                result = stage == AUTH ? UNSAFE : RENDER_FAILED;
            break;
        }
        result = server_state();
        if (result != READY) break;
        int limit = stage == AUTH ? 15 : 8;
        if (now.tv_sec - start.tv_sec >= limit + (now.tv_nsec < start.tv_nsec)) {
            fprintf(stderr, "[startx] Timeout at %s.\n", stages[stage]);
            result = stage == AUTH ? RETRY : RENDER_FAILED;
            break;
        }
        usleep(50000);
    }
    if (probe > 0) {
        int status = stop_child(probe);
        if (status < 0 || (WIFEXITED(status) && WEXITSTATUS(status) == UNSAFE)) result = UNSAFE;
    }
    close(report[0]);
    if (stage != AUTH && result != READY && !stopping)
        fprintf(stderr, "[startx] Mesa probe failed at %s.\n", stages[stage]);
    return stopping ? FAILED : result;
}

enum gpu { GPU_OTHER, GPU_I915, GPU_VIRGL };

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
    enum startup result = await_display(profile, true);
    if (result != RENDER_FAILED || stopping) return result;
    if (profile != SHADOW) return RETRY;
    fputs("[startx] Optional EGL unavailable; rechecking X11 for a 2D desktop.\n", stderr);
    return await_display(profile, false);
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
            return argc == 1 ? server_lost(profile) : finish(1);
        }
        if (done == g_client_pid) {
            g_client_pid = -1;
            if (argc == 1) {
                int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                if (stopping) return finish(0);
                if (code == SESSION_TEXT_CONSOLE) return finish(0);
                if (code == SESSION_DISPLAY_UNSAFE) return finish(code);
                if (code != SESSION_ROTATE && code != INSTALL_SESSION_START) {
                    /* Xorg closes sockets before becoming waitable. Give it a
                     * short grace period before attributing a disconnect to the client. */
                    for (int i = 0; i < 10 && !stopping; ++i) {
                        if (i) usleep(25000);
                        if (server_state() == RETRY) return server_lost(profile);
                    }
                    if (stopping) return finish(0);
                    fprintf(stderr, "[startx] Login client failed (status %d).\n", status);
                    return finish(1);
                }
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
