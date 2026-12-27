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
#include <libdrm/i915_drm.h>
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
        /* Nonempty temporary profiles are reclaimed by the login scope. */
        char config[sizeof(auth_dir) + sizeof("/system-config")];
        snprintf(config, sizeof(config), "%s/system-config", auth_dir);
        rmdir(config);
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
enum stage { AUTH, LOAD, INIT, CONFIG, WINDOW, CONTEXT, RENDERER, VERTEX, FRAGMENT, LINK,
             TEXTURE, DRAW, READBACK, SWAP, GC, UPLOAD, PRESENT, CLEANUP, COMPLETE };
static const char *const stages[] = {
    "Xauthority", "dlopen/dlsym", "eglInitialize", "EGL config", "X11 window",
    "EGL surface/context", "GL_RENDERER", "vertex shader", "fragment shader", "program link/setup",
    "texture upload", "glDrawArrays", "glReadPixels", "eglSwapBuffers",
    "X11 CreateGC", "X11 PutImage", "Xorg drawable readback", "cleanup", "exit"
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

enum { PROBE_SIZE = 16 };
/* RGBA texels in X11 row order: top left, top right, bottom left, bottom right. */
typedef GLubyte pattern_t[4][4];
static const pattern_t patterns[] = {
    {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 0, 255}},
    {{0, 255, 255, 255}, {255, 0, 255, 255}, {255, 255, 0, 255}, {0, 0, 255, 255}}
};

static int quadrant(int x, int y) {
    return 2 * (y >= PROBE_SIZE / 2) + (x >= PROBE_SIZE / 2);
}

struct probe_window {
    xcb_window_t id;
    xcb_colormap_t map;
    const xcb_visualtype_t *visual;
    uint8_t depth, bytes;
    bool lsb;
};

static bool open_probe_window(xcb_connection_t *conn, xcb_visualid_t visual, struct probe_window *w) {
    const xcb_setup_t *setup = xcb_get_setup(conn);
    xcb_screen_t *screen = xcb_setup_roots_iterator(setup).data;
    if (screen->width_in_pixels < PROBE_SIZE || screen->height_in_pixels < PROBE_SIZE) return false;
    if (!visual) visual = screen->root_visual;
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(screen); d.rem && !w->visual; xcb_depth_next(&d)) {
        for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem; xcb_visualtype_next(&v)) {
            if (v.data->visual_id == visual) {
                w->visual = v.data;
                w->depth = d.data->depth;
                break;
            }
        }
    }
    const xcb_visualtype_t *v = w->visual;
    if (!w->depth || !v || v->_class != XCB_VISUAL_CLASS_TRUE_COLOR ||
        !v->red_mask || !v->green_mask || !v->blue_mask || (v->red_mask & v->green_mask) ||
        ((v->red_mask | v->green_mask) & v->blue_mask)) return false;

    xcb_format_iterator_t fmt = xcb_setup_pixmap_formats_iterator(setup);
    while (fmt.rem && fmt.data->depth != w->depth) xcb_format_next(&fmt);
    /* A 16-pixel row of byte-sized pixels satisfies every X11 scanline pad. */
    if (!fmt.rem || fmt.data->bits_per_pixel < w->depth || fmt.data->bits_per_pixel > 32 ||
        fmt.data->bits_per_pixel % 8 || setup->image_byte_order > XCB_IMAGE_ORDER_MSB_FIRST) return false;
    w->bytes = fmt.data->bits_per_pixel / 8;
    w->lsb = setup->image_byte_order == XCB_IMAGE_ORDER_LSB_FIRST;

    xcb_colormap_t map = xcb_generate_id(conn);
    if (!x_success(conn, xcb_create_colormap_checked(conn, XCB_COLORMAP_ALLOC_NONE, map, screen->root, visual))) return false;
    w->map = map;
    xcb_window_t window = xcb_generate_id(conn);
    const uint32_t values[] = {0, 0, 1, map};
    if (!x_success(conn, xcb_create_window_checked(conn, w->depth, window, screen->root, 0, 0, PROBE_SIZE, PROBE_SIZE, 0,
            XCB_WINDOW_CLASS_INPUT_OUTPUT, visual, XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL |
            XCB_CW_OVERRIDE_REDIRECT | XCB_CW_COLORMAP, values))) return false;
    w->id = window;
    return x_success(conn, xcb_map_window_checked(conn, window));
}

static bool close_probe_window(xcb_connection_t *conn, const struct probe_window *w) {
    bool ok = true;
    if (w->id && !x_success(conn, xcb_destroy_window_checked(conn, w->id))) ok = false;
    if (w->map && !x_success(conn, xcb_free_colormap_checked(conn, w->map))) ok = false;
    return ok && xcb_flush(conn) > 0 && !xcb_connection_has_error(conn);
}

/* Each channel is either off or saturated, even on non-888 TrueColor visuals. */
static uint32_t pattern_pixel(const xcb_visualtype_t *visual, const GLubyte *rgb) {
    return (rgb[0] ? visual->red_mask : 0) | (rgb[1] ? visual->green_mask : 0) |
           (rgb[2] ? visual->blue_mask : 0);
}

static bool matches_pattern(const uint8_t *data, unsigned bytes, bool lsb,
                            const xcb_visualtype_t *visual, const pattern_t colors) {
    uint32_t rgb = visual->red_mask | visual->green_mask | visual->blue_mask;
    uint32_t expected[4];
    for (int i = 0; i < 4; ++i) expected[i] = pattern_pixel(visual, colors[i]);

    /* 16 pixels per row is already aligned to every X11 scanline pad. */
    for (int y = 0; y < PROBE_SIZE; ++y) {
        for (int x = 0; x < PROBE_SIZE; ++x, data += bytes) {
            uint32_t pixel = 0;
            for (unsigned b = 0; b < bytes; ++b)
                pixel = (pixel << 8) | data[lsb ? bytes - 1 - b : b];
            if ((pixel & rgb) != expected[quadrant(x, y)]) return false;
        }
    }
    return true;
}

/* Present may finish after SwapBuffers. GetImage checks Xorg's drawable only,
 * not physical KMS scanout. await_display also bounds a blocked XCB reply. */
static bool await_pattern(xcb_connection_t *conn, const struct probe_window *w, size_t frame) {
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start)) return false;
    for (;;) {
        xcb_generic_error_t *error = NULL;
        xcb_get_image_cookie_t cookie = xcb_get_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, w->id,
                                                      0, 0, PROBE_SIZE, PROBE_SIZE, UINT32_MAX);
        xcb_get_image_reply_t *image = xcb_get_image_reply(conn, cookie, &error);
        if (error || !image || xcb_connection_has_error(conn) || image->depth != w->depth ||
            image->visual != w->visual->visual_id || image->length != PROBE_SIZE * PROBE_SIZE * w->bytes / 4) {
            fprintf(stderr, "[startx] Invalid GetImage reply for frame %zu (X error %u).\n",
                    frame + 1, error ? error->error_code : 0);
            free(error);
            free(image);
            return false;
        }
        bool match = matches_pattern(xcb_get_image_data(image), w->bytes, w->lsb, w->visual, patterns[frame]);
        free(image);
        /* Unchecked requests issued by Mesa can report errors separately
         * from the GetImage reply on this private connection. */
        xcb_generic_event_t *event;
        while ((event = xcb_poll_for_queued_event(conn))) {
            if (!event->response_type) {
                const xcb_generic_error_t *err = (const xcb_generic_error_t *)event;
                fprintf(stderr, "[startx] X11 request %u failed: %u\n", err->major_code, err->error_code);
                free(event);
                return false;
            }
            free(event);
        }
        if (clock_gettime(CLOCK_MONOTONIC, &now)) return false;
        if (now.tv_sec - start.tv_sec >= 1 + (now.tv_nsec < start.tv_nsec)) {
            fprintf(stderr, "[startx] Xorg drawable timed out on frame %zu.\n", frame + 1);
            return false;
        }
        if (match) return true;
        usleep(16000);
    }
}

static int probe_shadow(xcb_connection_t *conn, int report) {
    struct probe_window w = {0};
    xcb_gcontext_t gc = XCB_NONE;
    bool passed = false;
    progress(report, WINDOW);
    if (!open_probe_window(conn, 0, &w)) goto out;
    gc = xcb_generate_id(conn);
    progress(report, GC);
    const uint32_t gc_values[] = {0, 0};
    if (!x_success(conn, xcb_create_gc_checked(conn, gc, w.id, XCB_GC_FOREGROUND | XCB_GC_BACKGROUND, gc_values))) goto out;

    for (size_t frame = 0; frame < sizeof(patterns) / sizeof(patterns[0]); ++frame) {
        uint8_t pixels[PROBE_SIZE * PROBE_SIZE * 4];
        memset(pixels, 0, sizeof(pixels));
        for (int y = 0; y < PROBE_SIZE; ++y) {
            for (int x = 0; x < PROBE_SIZE; ++x) {
                uint32_t pixel = pattern_pixel(w.visual, patterns[frame][quadrant(x, y)]);
                uint8_t *dst = pixels + (y * PROBE_SIZE + x) * w.bytes;
                for (unsigned b = 0; b < w.bytes; ++b)
                    dst[w.lsb ? b : w.bytes - 1 - b] = (uint8_t)(pixel >> (b * 8));
            }
        }
        progress(report, UPLOAD);
        if (!x_success(conn, xcb_put_image_checked(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, w.id, gc,
                PROBE_SIZE, PROBE_SIZE, 0, 0, 0, w.depth,
                PROBE_SIZE * PROBE_SIZE * w.bytes, pixels))) goto out;
        if (xcb_flush(conn) <= 0 || xcb_connection_has_error(conn)) goto out;
        progress(report, PRESENT);
        if (!await_pattern(conn, &w, frame)) goto out;
    }
    passed = true;
out:
    progress(report, CLEANUP);
    if (gc) x_success(conn, xcb_free_gc_checked(conn, gc));
    if (!close_probe_window(conn, &w)) passed = false;
    return passed ? READY : RENDER_FAILED;
}

static bool resource_error(int error) {
    return error == EMFILE || error == ENFILE || error == ENOMEM || error == ENOBUFS || error == EAGAIN;
}

static int probe_mesa(xcb_connection_t *conn, enum profile profile, int report, bool offscreen) {
    progress(report, LOAD);
    void *egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    void *gles = egl ? dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL) : NULL;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    GLuint shaders[2] = {0}, program = 0, texture = 0;
    struct probe_window probe = {0};
    bool initialized = false, current = false, passed = false;
    bool inconclusive = false;
    GLenum gl_error = GL_NO_ERROR;
    if (!egl || !gles) goto load_error;

#define LOAD_FN(lib, name) __typeof__(&name) p_##name = dlsym(lib, #name); \
    if (!p_##name) goto load_error
    LOAD_FN(egl, eglGetPlatformDisplay);
    LOAD_FN(egl, eglGetError);
    LOAD_FN(egl, eglCreatePbufferSurface);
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
    LOAD_FN(gles, glCreateShader);
    LOAD_FN(gles, glShaderSource);
    LOAD_FN(gles, glCompileShader);
    LOAD_FN(gles, glGetShaderiv);
    LOAD_FN(gles, glGetShaderInfoLog);
    LOAD_FN(gles, glDeleteShader);
    LOAD_FN(gles, glCreateProgram);
    LOAD_FN(gles, glAttachShader);
    LOAD_FN(gles, glBindAttribLocation);
    LOAD_FN(gles, glLinkProgram);
    LOAD_FN(gles, glGetProgramiv);
    LOAD_FN(gles, glGetProgramInfoLog);
    LOAD_FN(gles, glUseProgram);
    LOAD_FN(gles, glDeleteProgram);
    LOAD_FN(gles, glGetUniformLocation);
    LOAD_FN(gles, glUniform1i);
    LOAD_FN(gles, glGenTextures);
    LOAD_FN(gles, glBindTexture);
    LOAD_FN(gles, glTexParameteri);
    LOAD_FN(gles, glTexImage2D);
    LOAD_FN(gles, glDeleteTextures);
    LOAD_FN(gles, glViewport);
    LOAD_FN(gles, glVertexAttribPointer);
    LOAD_FN(gles, glEnableVertexAttribArray);
    LOAD_FN(gles, glDrawArrays);
    LOAD_FN(gles, glReadPixels);
    LOAD_FN(gles, glGetError);
#undef LOAD_FN

    /* Mesa's XCB platform accepts the exact peer-checked, authenticated socket. */
    progress(report, INIT);
    errno = 0;
    display = p_eglGetPlatformDisplay(EGL_PLATFORM_XCB_EXT, conn, NULL);
    if (display == EGL_NO_DISPLAY || !p_eglInitialize(display, NULL, NULL)) {
        inconclusive = resource_error(errno);
        goto out;
    }
    initialized = true;
    progress(report, CONFIG);
    const EGLint attrs[] = { EGL_SURFACE_TYPE, offscreen ? EGL_PBUFFER_BIT : EGL_WINDOW_BIT,
                             EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                             EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
    EGLConfig config;
    EGLint count, visual;
    if (!p_eglBindAPI(EGL_OPENGL_ES_API) || !p_eglChooseConfig(display, attrs, &config, 1, &count)) goto out;
    if (count != 1) { inconclusive = true; goto out; }
    if (!offscreen) {
        if (!p_eglGetConfigAttrib(display, config, EGL_NATIVE_VISUAL_ID, &visual) || !visual) goto out;
        progress(report, WINDOW);
        if (!open_probe_window(conn, visual, &probe)) goto out;
    }

    progress(report, CONTEXT);
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    const EGLint size[] = {EGL_WIDTH, PROBE_SIZE, EGL_HEIGHT, PROBE_SIZE, EGL_NONE};
    surface = offscreen ? p_eglCreatePbufferSurface(display, config, size)
                        : p_eglCreatePlatformWindowSurface(display, config, &probe.id, NULL);
    if (surface == EGL_NO_SURFACE) goto out;
    context = p_eglCreateContext(display, config, EGL_NO_CONTEXT, version);
    if (context == EGL_NO_CONTEXT || !p_eglMakeCurrent(display, surface, surface, context)) goto out;
    current = true;
    progress(report, RENDERER);
    const char *renderer = (const char *)p_glGetString(GL_RENDERER);
    if (!renderer || !*renderer) goto out;
    if (!offscreen) fprintf(stderr, "[startx] Mesa GL_RENDERER: %s\n", renderer);
    /* Mesa can silently substitute swrast for a failed hardware driver. */
    if (profile != SHADOW && (strcasestr(renderer, "softpipe") || strcasestr(renderer, "llvmpipe") ||
                              strcasestr(renderer, "swrast") || strcasestr(renderer, "software"))) goto out;
    /* crocus_get_name reports the Intel device name, not the driver name. */
    if (profile == CROCUS && !strcasestr(renderer, "Intel(R)")) goto out;

    /* Flip V so texture row zero appears at the top of the X drawable. */
    static const GLchar *const sources[] = {
        "attribute vec2 pos; varying mediump vec2 uv;"
        "void main() { gl_Position = vec4(pos, 0.0, 1.0);"
        " uv = pos * vec2(0.5, -0.5) + vec2(0.5); }",
        "precision mediump float; varying mediump vec2 uv; uniform sampler2D tex;"
        "void main() { gl_FragColor = texture2D(tex, uv); }"
    };
    for (int i = 0; i < 2; ++i) {
        progress(report, i ? FRAGMENT : VERTEX);
        shaders[i] = p_glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        if (!shaders[i]) goto out;
        p_glShaderSource(shaders[i], 1, &sources[i], NULL);
        p_glCompileShader(shaders[i]);
        GLint compiled = GL_FALSE;
        p_glGetShaderiv(shaders[i], GL_COMPILE_STATUS, &compiled);
        if ((gl_error = p_glGetError()) != GL_NO_ERROR || !compiled) {
            GLchar log[512] = {0};
            p_glGetShaderInfoLog(shaders[i], sizeof(log), NULL, log);
            fprintf(stderr, "[startx] Shader compilation failed: %s\n", log);
            goto out;
        }
    }
    progress(report, LINK);
    program = p_glCreateProgram();
    if (!program) goto out;
    p_glAttachShader(program, shaders[0]);
    p_glAttachShader(program, shaders[1]);
    p_glBindAttribLocation(program, 0, "pos");
    p_glLinkProgram(program);
    GLint linked = GL_FALSE;
    p_glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if ((gl_error = p_glGetError()) != GL_NO_ERROR || !linked) {
        GLchar log[512] = {0};
        p_glGetProgramInfoLog(program, sizeof(log), NULL, log);
        fprintf(stderr, "[startx] Program link failed: %s\n", log);
        goto out;
    }
    p_glUseProgram(program);
    GLint sampler = p_glGetUniformLocation(program, "tex");
    if (sampler < 0) goto out;
    p_glUniform1i(sampler, 0);
    static const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    p_glViewport(0, 0, PROBE_SIZE, PROBE_SIZE);
    p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
    p_glEnableVertexAttribArray(0);
    if ((gl_error = p_glGetError()) != GL_NO_ERROR) goto out;

    progress(report, TEXTURE);
    p_glGenTextures(1, &texture);
    if (!texture) goto out;
    p_glBindTexture(GL_TEXTURE_2D, texture);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    for (size_t frame = 0; frame < sizeof(patterns) / sizeof(patterns[0]); ++frame) {
        if (frame) progress(report, TEXTURE);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, patterns[frame]);
        if ((gl_error = p_glGetError()) != GL_NO_ERROR) goto out;
        progress(report, DRAW);
        p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        if ((gl_error = p_glGetError()) != GL_NO_ERROR) goto out;
        progress(report, READBACK);
        GLubyte pixels[PROBE_SIZE][PROBE_SIZE][4] = {0};
        p_glReadPixels(0, 0, PROBE_SIZE, PROBE_SIZE, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        if ((gl_error = p_glGetError()) != GL_NO_ERROR) goto out;
        for (int y = 0; y < PROBE_SIZE; ++y) {
            for (int x = 0; x < PROBE_SIZE; ++x) {
                /* ReadPixels starts at the bottom; X11 starts at the top. */
                if (memcmp(pixels[PROBE_SIZE - 1 - y][x], patterns[frame][quadrant(x, y)], 3)) {
                    fprintf(stderr, "[startx] Wrong RGB on frame %zu at (%d,%d).\n", frame + 1, x, y);
                    goto out;
                }
            }
        }
        if (offscreen) continue;
        progress(report, SWAP);
        if (!p_eglSwapBuffers(display, surface)) goto out;
        progress(report, PRESENT);
        if (!await_pattern(conn, &probe, frame)) goto out;
    }
    passed = true;
out:
    if (offscreen) {
        /* Preserve allocation errors before teardown overwrites them. A
         * teardown failure alone says nothing about the rendered pixels. */
        EGLint error = p_eglGetError();
        if (passed || error == EGL_BAD_ALLOC || error == EGL_BAD_MATCH ||
            gl_error == GL_OUT_OF_MEMORY || (current && p_glGetError() == GL_OUT_OF_MEMORY))
            inconclusive = true;
    }
    if (passed || offscreen) progress(report, CLEANUP);
    if (current) {
        if (texture) p_glDeleteTextures(1, &texture);
        if (program) {
            p_glUseProgram(0);
            p_glDeleteProgram(program);
        }
        for (int i = 0; i < 2; ++i)
            if (shaders[i]) p_glDeleteShader(shaders[i]);
        if (p_glGetError() != GL_NO_ERROR) passed = false;
        if (!p_eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) passed = false;
    }
    if (context != EGL_NO_CONTEXT && !p_eglDestroyContext(display, context)) passed = false;
    if (surface != EGL_NO_SURFACE && !p_eglDestroySurface(display, surface)) passed = false;
    if (initialized && !p_eglTerminate(display)) passed = false;
    if (!p_eglReleaseThread()) passed = false;
    if (!offscreen && !close_probe_window(conn, &probe)) passed = false;
    dlclose(gles);
    dlclose(egl);
    if (offscreen && xcb_connection_has_error(conn)) return RETRY;
    if (offscreen && !passed && inconclusive) return FAILED;
    return passed ? READY : RENDER_FAILED;
load_error:
    fprintf(stderr, "[startx] Mesa loader: %s\n", dlerror());
    if (gles) dlclose(gles);
    if (egl) dlclose(egl);
    /* EGL is optional for ShadowFB. Let launch_server run the independent
     * X11 PutImage/GetImage probe before accepting the 2D session. */
    return offscreen ? FAILED : RENDER_FAILED;
}

/* Check the peer on every new socket before transmitting the cookie. */
static int authenticated_display(xcb_connection_t **conn) {
    xauth_record_t record;
    if (read_authority(authority, geteuid(), getegid(), &record)) return UNSAFE;
    int fd = connect_display();
    if (fd < 0) return FAILED;
    if (!server_peer(fd)) { close(fd); return UNSAFE; }
    xcb_auth_info_t auth = {18, "MIT-MAGIC-COOKIE-1", 16, (char *)record.bytes + record.length - 16};
    *conn = xcb_connect_to_fd(fd, &auth);
    return *conn && !xcb_connection_has_error(*conn) && xcb_get_setup(*conn)->roots_len ? READY : UNSAFE;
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
    if (!server_peer(fd)) { close(fd); return UNSAFE; }
    if (write(fd, setup, sizeof(setup)) != sizeof(setup)) { close(fd); return FAILED; }
    for (size_t used = 0; used < sizeof(reply);) {
        ssize_t n = read(fd, reply + used, sizeof(reply) - used);
        if (n <= 0) { close(fd); return FAILED; }
        used += n;
    }
    close(fd);
    if (reply[0] != 0 || reply[2] != 11 || reply[3]) return UNSAFE;
    xcb_connection_t *conn = NULL;
    int result = authenticated_display(&conn);
    if (result == READY) result = render ? probe_mesa(conn, profile, report, false) : probe_shadow(conn, report);
    if (conn) xcb_disconnect(conn);
    if (result == READY) progress(report, COMPLETE);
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
    fputs("[startx] X server lost after display verification.\n", stderr);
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
        /* One deadline covers shader compilation, both frames and teardown. */
        while (read(report[0], &next, 1) == 1 && next > AUTH && next <= COMPLETE) {
            if (stage == AUTH) start = now;
            stage = next;
        }
        if (done > 0) {
            if ((WIFEXITED(status) && WEXITSTATUS(status) == UNSAFE) ||
                (!WIFEXITED(status) && stage == AUTH)) { result = UNSAFE; break; }
            result = server_state();
            if (result == READY && (!WIFEXITED(status) || WEXITSTATUS(status) != READY ||
                                    stage != COMPLETE))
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
        fprintf(stderr, "[startx] %s probe failed at %s.\n", render ? "Mesa" : "X11 2D", stages[stage]);
    return stopping ? FAILED : result;
}

static int i915_param(int fd, int key) {
    int value = -1;
    struct drm_i915_getparam query = {.param = key, .value = &value};
    return ioctl(fd, DRM_IOCTL_I915_GETPARAM, &query) ? -1 : value;
}

static bool crocus_supported(int fd) {
    /* Intersection of i915_pci_probe (Ivy Bridge) and Mesa's Crocus IDs.
     * The wider generation ranges in i915_pciids.h only classify devices. */
    int id = i915_param(fd, I915_PARAM_CHIPSET_ID);
    switch (id) {
        case 0x0152: case 0x0156: case 0x015a:
        case 0x0162: case 0x0166: case 0x016a:
            break;
        default:
            fprintf(stderr, "[startx] Missing or unsupported i915 chipset ID (%d).\n", id);
            return false;
    }

    /* crocus_batch.c submits a render batch first, indexed by handle LUT,
     * with a syncobj signal on every batch. KMS blits alone don't qualify. */
    static const int required[] = {
        I915_PARAM_HAS_GEM, I915_PARAM_HAS_EXECBUF2, I915_PARAM_HAS_EXEC_NO_RELOC,
        I915_PARAM_HAS_EXEC_HANDLE_LUT, I915_PARAM_HAS_EXEC_BATCH_FIRST,
        I915_PARAM_HAS_EXEC_FENCE_ARRAY
    };
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); ++i) {
        if (i915_param(fd, required[i]) != 1) {
            fprintf(stderr, "[startx] i915 %04x lacks required GETPARAM %d; using ShadowFB.\n",
                    (unsigned)id, required[i]);
            return false;
        }
    }
    struct drm_get_cap sync = {.capability = DRM_CAP_SYNCOBJ};
    struct drm_i915_gem_get_aperture aperture = {0};
    return !ioctl(fd, DRM_IOCTL_GET_CAP, &sync) && sync.value == 1 &&
           !ioctl(fd, DRM_IOCTL_I915_GEM_GET_APERTURE, &aperture) &&
           aperture.aper_available_size && aperture.aper_available_size <= aperture.aper_size;
}

static enum profile initial_profile(void) {
    const char *sw = getenv("XORG_SW");
    if (sw && !strcmp(sw, "1")) {
        puts("[startx] Forced software fallback via XORG_SW=1 (xorg-sw.conf)");
        return SHADOW;
    }
    int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) return SHADOW;
    char name[64] = {0};
    struct drm_version version = {.name_len = sizeof(name) - 1, .name = name};
    enum profile profile = SHADOW;
    if (!ioctl(fd, DRM_IOCTL_VERSION, &version)) {
        if (!strcmp(name, "i915")) {
            if (crocus_supported(fd)) profile = CROCUS;
        } else if (!strcmp(name, "virtio_gpu")) {
            uint64_t features = 0;
            struct drm_virtgpu_getparam param = {
                .param = VIRTGPU_PARAM_3D_FEATURES, .value = (uintptr_t)&features
            };
            if (!ioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &param) && features == 1) profile = VIRGL;
        }
    }
    close(fd);
    return profile;
}

static int configure_mesa(enum profile profile) {
    if (unsetenv("CROCUS_GEN8") || unsetenv("INTEL_NO_HW") || unsetenv("GALLIUM_DRIVER") ||
        unsetenv("LIBGL_ALWAYS_SOFTWARE") || unsetenv("MESA_LOADER_DRIVER_OVERRIDE")) return -1;
    if (profile == SHADOW)
        return setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1) || setenv("GALLIUM_DRIVER", "softpipe", 1);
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

enum { PING_INTERVAL = 2, PING_TIMEOUT = 5, PING_FAILURES = 3,
       RENDER_INTERVAL = 30, RENDER_TIMEOUT = 10, RENDER_RECHECK = 5,
       RENDER_FAILURES = 3, CLOSE_GRACE = 15 };
enum monitor_job { PING_XORG, CHECK_MESA, CLOSE_CLIENTS };

static xcb_atom_t existing_atom(xcb_connection_t *conn, const char *name) {
    xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(conn, xcb_intern_atom(conn, 1, strlen(name), name), NULL);
    xcb_atom_t atom = reply ? reply->atom : XCB_NONE;
    free(reply);
    return atom;
}

/* Ask the WM to negotiate WM_DELETE_WINDOW for managed clients. Leave the
 * desktop and greeter running so a pending logout or power request can win. */
static int request_client_close(xcb_connection_t *conn) {
    xcb_window_t root = xcb_setup_roots_iterator(xcb_get_setup(conn)).data->root;
    xcb_atom_t list = existing_atom(conn, "_NET_CLIENT_LIST");
    xcb_atom_t close = existing_atom(conn, "_NET_CLOSE_WINDOW");
    if (!list || !close) return FAILED;
    xcb_get_property_reply_t *reply = xcb_get_property_reply(conn,
        xcb_get_property(conn, 0, root, list, XCB_ATOM_WINDOW, 0, 4096), NULL);
    if (!reply || reply->format != 32 || reply->type != XCB_ATOM_WINDOW || reply->value_len > 4096 ||
        reply->value_len > reply->length) {
        free(reply);
        return FAILED;
    }
    const xcb_window_t *windows = xcb_get_property_value(reply);
    xcb_client_message_event_t event = {.response_type = XCB_CLIENT_MESSAGE, .format = 32, .type = close};
    event.data.data32[0] = XCB_CURRENT_TIME;
    event.data.data32[1] = 2; /* pager/session manager */
    for (uint32_t i = 0; i < reply->value_len; ++i) {
        event.window = windows[i];
        xcb_send_event(conn, 0, root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                       (const char *)&event);
    }
    free(reply);
    return xcb_flush(conn) > 0 ? READY : FAILED;
}

/* Keep even the X11 handshake and flush out of the supervisor. GetInputFocus
 * needs a server round trip, but neither touches scanout nor wakes DPMS. */
static int monitor_display(int report, enum profile profile, enum monitor_job job) {
    signal(SIGTERM, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    signal(SIGPIPE, SIG_IGN);
    xcb_connection_t *conn = NULL;
    errno = 0;
    int result = authenticated_display(&conn);
    if (result != READY && (resource_error(errno) ||
                            (conn && xcb_connection_has_error(conn) == XCB_CONN_CLOSED_MEM_INSUFFICIENT)))
        result = RETRY;
    if (result == READY && job == CHECK_MESA) {
        result = probe_mesa(conn, profile, report, true);
        if (result == READY) progress(report, COMPLETE);
    } else if (result == READY && job == CLOSE_CLIENTS) {
        result = request_client_close(conn);
    }
    while (job == PING_XORG && result == READY) {
        xcb_get_input_focus_cookie_t request = xcb_get_input_focus(conn);
        xcb_get_input_focus_reply_t *reply = xcb_get_input_focus_reply(conn, request, NULL);
        int error = xcb_connection_has_error(conn);
        if (!reply || error) result = error == XCB_CONN_CLOSED_MEM_INSUFFICIENT ? RETRY : FAILED;
        free(reply);
        if (result != READY) break;
        progress(report, COMPLETE);
        sleep(PING_INTERVAL);
    }
    if (conn) xcb_disconnect(conn);
    return result;
}

static pid_t start_monitor(enum profile profile, enum monitor_job job, int *report, int inherited) {
    int pipefd[2];
    if (pipe2(pipefd, O_NONBLOCK | O_CLOEXEC)) return -1;
    pid_t pid = fork();
    if (!pid) {
        if (inherited >= 0) close(inherited);
        close(pipefd[0]);
        _exit(monitor_display(pipefd[1], profile, job));
    }
    close(pipefd[1]);
    if (pid > 0) *report = pipefd[0];
    else close(pipefd[0]);
    return pid;
}

struct render_watch {
    pid_t pid;
    int report, failures;
    int64_t deadline, grace;
    unsigned char stage, last_driver_stage;
    bool timed_out;
};

/* The ping process stays independent: neither an EGL stall nor an XCB
 * heartbeat may advance or reset the other probe's deadline. */
static void poll_renderer(struct render_watch *w, enum profile profile, int ping_fd,
                          int64_t now, pid_t done, int status, bool heartbeat) {
    if (w->pid > 0) {
        unsigned char stage;
        while (read(w->report, &stage, 1) == 1 && stage <= COMPLETE) {
            w->stage = stage;
            if (stage >= INIT && stage <= READBACK) w->last_driver_stage = stage;
        }
        if (done != w->pid) {
            if (!w->timed_out && now >= w->deadline) {
                w->timed_out = true;
                kill(w->pid, SIGKILL);
            }
            return;
        }
        close(w->report);
        w->pid = -1;
        if (w->grace) return;
        bool driver = w->stage >= INIT && w->stage <= READBACK;
        bool crash = WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGBUS ||
                                             WTERMSIG(status) == SIGABRT || WTERMSIG(status) == SIGILL);
        if (w->last_driver_stage && WIFEXITED(status) && WEXITSTATUS(status) == RENDER_FAILED) {
            ++w->failures;
        } else if (driver && (crash || (w->timed_out && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL))) {
            ++w->failures;
        } else {
            /* Authentication, loader, allocation and teardown failures are
             * inconclusive. Require consecutive independent driver failures. */
            w->failures = 0;
        }
        if (w->failures)
            fprintf(stderr, "[startx] Mesa %s at %s (%d/%d).\n", w->timed_out ? "timeout" : "failure",
                    stages[w->last_driver_stage], w->failures, RENDER_FAILURES);
        w->deadline = now + (w->failures ? RENDER_RECHECK : RENDER_INTERVAL) * 1000;
        return;
    }
    /* Require a fresh round trip after the last failed render, and give
     * waitpid priority over starting any new work. */
    if (!heartbeat || done || w->grace) return;
    bool closing = w->failures >= RENDER_FAILURES;
    if (!closing && now < w->deadline) return;
    w->pid = start_monitor(profile, closing ? CLOSE_CLIENTS : CHECK_MESA, &w->report, ping_fd);
    if (w->pid < 0) {
        w->failures = 0;
        w->deadline = now + RENDER_RECHECK * 1000;
        return;
    }
    w->stage = w->last_driver_stage = AUTH;
    w->timed_out = false;
    w->deadline = now + (closing ? PING_TIMEOUT : RENDER_TIMEOUT) * 1000;
    if (closing) {
        fputs("[startx] Persistent Mesa failure; requesting orderly client shutdown.\n", stderr);
        w->grace = now + CLOSE_GRACE * 1000;
    }
}

enum session_end { SUPERVISOR_STOP, CLIENT_EXIT, SERVER_LOST, RENDERER_LOST };

/* Only clear PIDs after reaping them: finish must still stop a hung Xorg. */
static enum session_end supervise_display(enum profile profile, int *status) {
    enum session_end ended = SUPERVISOR_STOP;
    struct render_watch render = {.pid = -1, .report = -1};
    pid_t probe = -1;
    int report = -1, failures = 0;
    int64_t deadline = 0;
    bool timed_out = false;
    while (!stopping) {
        pid_t done = waitpid(-1, status, WNOHANG);
        if (done < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (done == g_client_pid) {
            g_client_pid = -1;
            ended = CLIENT_EXIT;
            break;
        }
        if (done == g_server_pid) {
            g_server_pid = -1;
            fputs("[startx] Xorg process exited.\n", stderr);
            ended = SERVER_LOST;
            break;
        }
        struct timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts)) break;
        int64_t now = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        bool heartbeat = false;
        if (!render.deadline) render.deadline = now + RENDER_INTERVAL * 1000;
        if (probe > 0) {
            unsigned char beats[64];
            /* Consume late replies before evaluating the deadline, including
             * when startx itself was delayed by a busy machine. */
            ssize_t n;
            do n = read(report, beats, sizeof(beats)); while (n < 0 && errno == EINTR);
            if (n > 0) {
                heartbeat = true;
                failures = 0;
                deadline = now + (PING_INTERVAL + PING_TIMEOUT) * 1000;
            }
            if (done == probe) {
                close(report);
                probe = -1;
                if (timed_out || (WIFEXITED(*status) && WEXITSTATUS(*status) != RETRY)) {
                    fprintf(stderr, "[startx] Xorg %s (%d/%d).\n",
                            timed_out ? "reply timed out" : "probe connection lost",
                            ++failures, PING_FAILURES);
                } else {
                    fputs("[startx] Monitor interrupted; restarting probe.\n", stderr);
                }
                deadline = now + PING_INTERVAL * 1000;
                continue;
            }
            if (!timed_out && now >= deadline) {
                kill(probe, SIGKILL);
                timed_out = true;
            }
        } else if (failures >= PING_FAILURES) {
            /* Drain pending client exits (logout, rotation, installer) first. */
            if (!done) {
                ended = SERVER_LOST;
                break;
            }
        } else if (now >= deadline) {
            probe = start_monitor(profile, PING_XORG, &report, render.pid > 0 ? render.report : -1);
            /* Local resource pressure is not evidence of an Xorg hang. */
            timed_out = false;
            deadline = now + (probe > 0 ? PING_TIMEOUT : PING_INTERVAL) * 1000;
        }
        if (profile != SHADOW) {
            poll_renderer(&render, profile, report, now, done, done ? *status : 0, heartbeat && !stopping);
            if (!done && render.grace && now >= render.grace) {
                ended = RENDERER_LOST;
                break;
            }
        }
        if (!done) usleep(100000);
    }
    if (render.pid > 0) {
        close(render.report);
        stop_child(render.pid);
    }
    if (probe > 0) {
        close(report);
        stop_child(probe);
    }
    return ended;
}

static void print_banner(void) {
    printf(COLOR_CYAN "========================================================\n" COLOR_RESET);
    printf(COLOR_BOLD "  SzpontOS startx — Szpont Experience Session Launcher\n" COLOR_RESET);
    printf("  (C) Copyright by Szpont Industries. All rights reserved.\n");
    printf(COLOR_CYAN "========================================================\n" COLOR_RESET);
}

static int choose_client_profile(const char *home, bool *system_profile) {
    while (!*system_profile) {
        int result = settings_login(home, 1);
        const char *reason;
        switch (result) {
        case SETTINGS_OK: return 0;
        case SETTINGS_BUSY: reason = "Settings save in progress; retry when it finishes"; break;
        case SETTINGS_CONFLICT: reason = "Conflicting account profile changes"; break;
        case SETTINGS_INVALID: reason = "Damaged settings journal"; break;
        case SETTINGS_OWNER: reason = "Unsafe profile ownership or permissions"; break;
        case SETTINGS_IO: reason = "Account profile I/O error"; break;
        default:
            perror("[startx] Cannot activate account settings");
            return -1;
        }
        fprintf(stderr, "[startx] %s.\n", reason);
        if (!isatty(STDIN_FILENO) || !isatty(STDERR_FILENO)) {
            fputs("[startx] Retry later or use startx --system-profile -- CLIENT [ARGS...]\n", stderr);
            return -1;
        }
        for (;;) {
            fputs("[startx] [r]etry, [s]ystem settings for this session only, or [c]ancel (default): ", stderr);
            fflush(stderr);
            int choice = getchar();
            if (choice == EOF || choice == '\n') return -1;
            int end = getchar();
            if (end != '\n') {
                while (end != EOF && end != '\n') end = getchar();
                if (end == EOF) return -1;
                continue;
            }
            if (choice == 'c' || choice == 'C') return -1;
            if (choice == 'r' || choice == 'R') break;
            if (choice == 's' || choice == 'S') {
                *system_profile = true;
                break;
            }
        }
    }
    return 0;
}

int main(int argc, char *argv[]) {
    bool system_profile = argc > 1 && !strcmp(argv[1], "--system-profile");
    int first = system_profile ? 2 : 1;
    bool separator = first < argc && !strcmp(argv[first], "--");
    if (separator) ++first;
    if (argc != 1 && (first >= argc || !*argv[first] || (!separator && argv[first][0] == '-'))) {
        fputs("Usage: startx [[--system-profile] [--] CLIENT [ARGS...]]\n", stderr);
        return 2;
    }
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
    /* Never trust a caller's HOME or XDG overrides across account changes. */
    struct passwd *account = getpwuid(geteuid());
    if (!account || !account->pw_dir || *account->pw_dir != '/' || !account->pw_name ||
        getuid() != geteuid() || getgid() != getegid()) {
        fputs("[startx] Invalid account identity or home directory.\n", stderr);
        return 1;
    }
    if (setenv("HOME", account->pw_dir, 1) || setenv("USER", account->pw_name, 1) ||
        setenv("LOGNAME", account->pw_name, 1) || unsetenv("XDG_CONFIG_HOME") ||
        unsetenv("SZPONT_SYSTEM_ONLY") || setenv("XDG_CURRENT_DESKTOP", "SzpontOS", 1) ||
        setenv("XDG_SESSION_TYPE", "x11", 1)) {
        perror("[startx] Cannot prepare account environment");
        return 1;
    }
    if (argc == 1) {
        if (load_system_session_settings()) {
            perror("[startx] Cannot load login manager settings");
            return 1;
        }
    } else if (choose_client_profile(account->pw_dir, &system_profile)) return 1;
    print_banner();

    const char *display = ":0";
    const char *server_bin = "/usr/bin/Xorg";
    struct stat st;
    if (lstat(server_bin, &st) || !S_ISREG(st.st_mode) || access(server_bin, X_OK)) {
        fputs("[startx] Xorg unavailable\n", stderr);
        return 1;
    }

    char *login_args[] = {"/usr/bin/szpontlogin", (char *)display, NULL};
    if (argc == 1 && access(login_args[0], X_OK)) {
        login_args[0] = "/bin/szpontlogin";
        if (access(login_args[0], X_OK)) {
            perror("[startx] Login manager unavailable");
            return 1;
        }
    }
    char **client_args = argc == 1 ? login_args : argv + first;
    const char *client_bin = client_args[0];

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
    /* A TTY can launch multiple sessions. Give each a fresh, verified
     * runtime so settings_system_session never reuses an earlier profile. */
    if (system_profile && (setenv("XDG_RUNTIME_DIR", auth_dir, 1) || settings_system_session())) {
        perror("[startx] Cannot isolate system settings");
        return finish(1);
    }

    setenv("TERM", "xterm-256color", 0);
    setenv("COLORTERM", "truecolor", 0);
    setenv("PATH", "/bin:/usr/bin:/usr/tbin:/usr/local/bin:/sbin:/usr/sbin", 0);
    if (argc == 1) unsetenv("XDG_RUNTIME_DIR");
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
        if (stopping) _exit(1);
        execvp(client_bin, client_args);
        perror("[startx] Failed to execute client");
        _exit(1);
    }
    setpgid(g_client_pid, g_client_pid);

    /* PID 1 drains the terminal scope before creating another display. */
    int status;
    enum session_end ended = supervise_display(profile, &status);
    if (!stopping) {
        if (ended == RENDERER_LOST) {
            pid_t done;
            do done = waitpid(g_client_pid, &status, WNOHANG); while (done < 0 && errno == EINTR && !stopping);
            if (done == g_client_pid) {
                g_client_pid = -1;
                ended = CLIENT_EXIT;
            } else {
                int code = finish(argc == 1 ? SESSION_ACCEL_LOST : 1);
                return stopping && argc == 1 ? 0 : code;
            }
        }
        if (ended == SERVER_LOST) {
            return argc == 1 ? server_lost(profile) : finish(1);
        }
        if (ended == CLIENT_EXIT) {
            if (argc == 1) {
                int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                if (stopping) return finish(0);
                if (code == SESSION_TEXT_CONSOLE) return finish(0);
                if (code == SESSION_DISPLAY_UNSAFE) return finish(code);
                if (session_power_request(code)) {
                    if (server_state() != READY) return server_lost(profile);
                } else if (code != SESSION_ROTATE && code != INSTALL_SESSION_START) {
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
                if (stopping) return 0;
                if (!standalone.inode) return code;
                unsetenv(SESSION_PARENT);
                unsetenv(SESSION_INODE);
                const char *resume = code == INSTALL_SESSION_START ? "install" :
                                     code == SESSION_CONFIRM_RESTART ? "restart" :
                                     code == SESSION_CONFIRM_POWER_OFF ? "poweroff" : "login";
                if (setenv(SESSION_RESUME, resume, 1)) return 1;
                execl("/usr/bin/startx", "startx", (char *)NULL);
                return 1;
            }
            return finish(WIFEXITED(status) ? WEXITSTATUS(status) : 1);
        }
    }
    return finish(stopping && argc == 1 ? 0 : 1);
}
