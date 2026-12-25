#ifndef SZPONT_LOGIN_SESSION_H
#define SZPONT_LOGIN_SESSION_H

#include "session_settings.h"
#include <dirent.h>
#include <errno.h>
#include <grp.h>
#include <linux/szpont_session.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define SESSION_PARENT "SZPONT_SESSION_PARENT"
#define SESSION_PREFIX "/run/szpont-"
#define SESSION_TEXT_CONSOLE 42

typedef struct {
    char path[64];
    ino_t inode;
} session_parent_t;

static inline int revoke_session(pid_t leader) {
    if (leader <= 1) { errno = EINVAL; return -1; }
    return prctl(PR_SZPONT_REVOKE, (unsigned long)leader, 0UL, 0UL, 0UL);
}

static inline int check_run(void) {
    struct stat st;
    if (lstat("/run", &st)) return -1;
    if (!S_ISDIR(st.st_mode) || st.st_uid || st.st_gid || (st.st_mode & 0022)) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

/* Only the supervisor can add or replace entries here. Never adopt an
 * existing directory, even after PID reuse or an interrupted startup. */
static inline int create_session_parent(session_parent_t *parent) {
    static unsigned serial;
    struct stat st;
    if (check_run()) return -1;
    snprintf(parent->path, sizeof(parent->path), SESSION_PREFIX "%d-%u", getpid(), ++serial);
    if (mkdir(parent->path, 0711)) return -1;
    if (chmod(parent->path, 0711) || lstat(parent->path, &st) || !S_ISDIR(st.st_mode) ||
        st.st_uid || st.st_gid || (st.st_mode & 07777) != 0711) {
        rmdir(parent->path);
        errno = EACCES;
        return -1;
    }
    parent->inode = st.st_ino;
    return 0;
}

static inline int session_parent(session_parent_t *parent) {
    const char *path = getenv(SESSION_PARENT);
    struct stat st;
    const size_t prefix = sizeof(SESSION_PREFIX) - 1;
    if (!path || strncmp(path, SESSION_PREFIX, prefix) || !path[prefix] ||
        strlen(path) >= sizeof(parent->path) || strspn(path + prefix, "0123456789-") != strlen(path + prefix) ||
        check_run() ||
        lstat(path, &st) || !S_ISDIR(st.st_mode) || st.st_uid || st.st_gid ||
        (st.st_mode & 07777) != 0711) {
        errno = EACCES;
        return -1;
    }
    strcpy(parent->path, path);
    parent->inode = st.st_ino;
    return 0;
}

/* The root-owned parent is sealed before walking. Do not follow links,
 * and reopen after deletion because tmpfs compacts its directory indices. */
static inline int remove_runtime_tree(char path[256]) {
    size_t len = strlen(path);
    for (;;) {
        DIR *dir = opendir(path);
        if (!dir) return -1;
        struct dirent *entry;
        errno = 0;
        do { entry = readdir(dir); }
        while (entry && (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")));
        if (!entry) {
            int error = errno;
            closedir(dir);
            if (error) { errno = error; return -1; }
            return 0;
        }
        if (!*entry->d_name || strchr(entry->d_name, '/') || len + 1 + strlen(entry->d_name) >= 256) {
            closedir(dir);
            errno = EINVAL;
            return -1;
        }
        ino_t inode = entry->d_ino;
        path[len] = '/';
        strcpy(path + len + 1, entry->d_name);
        closedir(dir);
        struct stat st;
        if (lstat(path, &st)) return -1;
        if (st.st_ino != inode) { errno = EACCES; return -1; }
        if (S_ISDIR(st.st_mode)) {
            if (remove_runtime_tree(path) || rmdir(path)) return -1;
        } else if (unlink(path)) return -1;
        path[len] = 0;
    }
}

/* A greeter has at most one login at a time. PID 1 retains the same
 * parent across exec and can finish cleanup if either X endpoint dies. */
static inline int clean_session_parent(const session_parent_t *parent, bool final) {
    struct stat st;
    char path[256];
    if (check_run() || lstat(parent->path, &st)) return -1;
    if (!S_ISDIR(st.st_mode) || st.st_uid || st.st_gid || (st.st_mode & 0022) ||
        st.st_ino != parent->inode) { errno = EACCES; return -1; }
    strcpy(path, parent->path);
    if (chmod(path, 0700) || remove_runtime_tree(path)) return -1;
    return final ? rmdir(path) : chmod(path, 0711);
}

static inline int check_runtime(const char *path, uid_t uid, gid_t gid, ino_t *inode) {
    struct stat st;
    if (lstat(path, &st)) return -1;
    if (!S_ISDIR(st.st_mode) || (st.st_mode & 07777) != 0700 || st.st_uid != uid ||
        st.st_gid != gid || (*inode && *inode != st.st_ino)) { errno = EACCES; return -1; }
    *inode = st.st_ino;
    return 0;
}

/* Called only in the process about to exec. The CLI already owns its tty;
 * the desktop must detach from the display manager's controlling terminal. */
static inline int prepare_login_session(const struct passwd *pw, const session_parent_t *parent,
                                        bool desktop, bool live) {
    if (!pw || !pw->pw_name || !*pw->pw_name || !pw->pw_dir || *pw->pw_dir != '/' ||
        !pw->pw_shell || *pw->pw_shell != '/' || (!live && pw->pw_uid < 1000)) {
        errno = EACCES;
        return -1;
    }
    if (desktop && setsid() < 0) return -1;
    if (prctl(PR_SZPONT_LOGIN, 0UL, 0UL, 0UL, 0UL)) return -1;
    session_parent_t current;
    if (session_parent(&current) || current.inode != parent->inode || strcmp(current.path, parent->path)) {
        errno = EACCES;
        return -1;
    }
    char runtime[96];
    ino_t inode = 0;
    snprintf(runtime, sizeof(runtime), "%s/%d", parent->path, getpid());
    if (mkdir(runtime, 0700) || check_runtime(runtime, 0, 0, &inode) ||
        chown(runtime, pw->pw_uid, pw->pw_gid) || check_runtime(runtime, pw->pw_uid, pw->pw_gid, &inode))
        return -1;
    signal(SIGTTIN, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    signal(SIGTSTP, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    if (initgroups(pw->pw_name, pw->pw_gid) || setgid(pw->pw_gid) || setuid(pw->pw_uid)) return -1;
    if (getuid() != pw->pw_uid || geteuid() != pw->pw_uid || getgid() != pw->pw_gid || getegid() != pw->pw_gid) {
        errno = EACCES;
        return -1;
    }
    if (chdir(pw->pw_dir) || access(pw->pw_dir, X_OK) ||
        check_runtime(runtime, pw->pw_uid, pw->pw_gid, &inode) || access(runtime, R_OK | W_OK | X_OK)) return -1;

    const char *keys[] = {"TERM", "DISPLAY", "MESA_LOADER_DRIVER_OVERRIDE", "CROCUS_GEN8", "WINDOWPATH"};
    char values[sizeof(keys) / sizeof(keys[0])][128];
    size_t count = desktop ? sizeof(keys) / sizeof(keys[0]) : 1;
    for (size_t i = 0; i < count; ++i) {
        const char *value = getenv(keys[i]);
        if (value && strlen(value) >= sizeof(values[i])) { errno = E2BIG; return -1; }
        strcpy(values[i], value ? value : "");
    }
    if (clearenv()) return -1;
    for (size_t i = 0; i < count; ++i)
        if (*values[i] && setenv(keys[i], values[i], 1)) return -1;
    if (setenv("USER", pw->pw_name, 1) || setenv("LOGNAME", pw->pw_name, 1) ||
        setenv("HOME", pw->pw_dir, 1) || setenv("SHELL", pw->pw_shell, 1) ||
        setenv("PATH", "/bin:/usr/bin:/usr/tbin:/usr/local/bin:/sbin:/usr/sbin", 1) ||
        setenv("ENV", "/etc/shrc", 1) || setenv("TERM", "xterm-256color", 0) ||
        setenv("COLORTERM", "truecolor", 1) || setenv("XDG_SESSION_TYPE", desktop ? "x11" : "tty", 1)) return -1;
    if (setenv("XDG_RUNTIME_DIR", runtime, 1)) return -1;
    if (desktop && (setenv("XDG_CURRENT_DESKTOP", "SzpontOS", 1) ||
                    (live && setenv("SZPONT_LIVE_INSTALLER", "1", 1)))) return -1;
    load_session_settings();
    return getenv("LANG") && getenv("TZ") && getenv("XKB_DEFAULT_LAYOUT") ? 0 : -1;
}
#endif
