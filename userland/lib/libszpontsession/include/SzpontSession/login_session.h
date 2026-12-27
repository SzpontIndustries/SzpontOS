#ifndef SZPONT_LOGIN_SESSION_H
#define SZPONT_LOGIN_SESSION_H

#include <SzpontSession/settings_recovery.h>
#include <SzpontSession/settings_console_repair.h>
#include <SzpontSession/profile_repair.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/szpont_session.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SESSION_PARENT "SZPONT_SESSION_PARENT"
#define SESSION_INODE "SZPONT_SESSION_INODE"
#define SESSION_PREFIX "/run/szpont-"
#define SESSION_TEXT_CONSOLE 42
#define SESSION_ROTATE 43
#define SESSION_DISPLAY_UNSAFE 44
/* Only startx may report loss of a verified, running display. */
#define SESSION_ACCEL_LOST 45
#define SESSION_SHADOW_LOST 46
/* Requests to show a confirmation on a fresh display, never power commands. */
#define SESSION_CONFIRM_RESTART 47
#define SESSION_CONFIRM_POWER_OFF 48
#define SESSION_RESUME "SZPONT_GREETER_RESUME"
#define XAUTH_FILE "/Xauthority"

static inline bool session_power_request(int code) {
    return code == SESSION_CONFIRM_RESTART || code == SESSION_CONFIRM_POWER_OFF;
}

typedef struct {
    char path[64];
    ino_t inode;
    pid_t revoked;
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
    if (lstat(parent->path, &st)) {
        /* Preserve the identity for rollback even if path lookup failed. */
        DIR *dir = opendir("/run");
        if (!dir) return -1;
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            if (!strcmp(entry->d_name, parent->path + sizeof("/run/") - 1)) {
                parent->inode = entry->d_ino;
                break;
            }
        }
        closedir(dir);
        return -1;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid || st.st_gid || (st.st_mode & 0022)) {
        errno = EACCES;
        return -1;
    }
    parent->inode = st.st_ino;
    parent->revoked = 0;
    return chmod(parent->path, 0711);
}

static inline int session_parent(session_parent_t *parent) {
    const char *path = getenv(SESSION_PARENT);
    const char *identity = getenv(SESSION_INODE);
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
    char expected[32];
    snprintf(expected, sizeof(expected), "%lu", (unsigned long)st.st_ino);
    if (!identity || strcmp(identity, expected)) { errno = EACCES; return -1; }
    strcpy(parent->path, path);
    parent->inode = st.st_ino;
    parent->revoked = 0;
    return 0;
}

/* Restart at index zero after each mutation: tmpfs compacts its entries. */
static inline int runtime_entry(const char *dirpath, ino_t inode, char path[256], struct stat *st) {
    DIR *dir = opendir(dirpath);
    if (!dir) return -1;
    if (fstat(dirfd(dir), st) || !S_ISDIR(st->st_mode) || st->st_ino != inode) {
        closedir(dir);
        errno = EACCES;
        return -1;
    }
    struct dirent *entry;
    errno = 0;
    do { entry = readdir(dir); }
    while (entry && (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")));
    int error = errno;
    ino_t expected = entry ? entry->d_ino : 0;
    if (entry && (!expected || !*entry->d_name || strchr(entry->d_name, '/') ||
                  snprintf(path, 256, "%s/%s", dirpath, entry->d_name) >= 256)) error = EINVAL;
    if (closedir(dir)) return -1;
    if (error) { errno = error; return -1; }
    if (!expected) return 0;
    if (lstat(path, st)) return -1;
    if (st->st_ino != expected) { errno = EACCES; return -1; }
    return 1;
}

/* Only the sealed, root-owned parent holds work items. A published login
 * is named PID-inode; .inode is an already revoked subtree. Moving each
 * directory up keeps paths within the VFS limit even after deep renames.
 * Return 1 to yield to other terminals, 0 when done, -1 to retry later. */
static inline int cleanup_batch(session_parent_t *parent, bool final, bool standalone) {
    struct stat st;
    if (check_run()) return -1;
    if (lstat(parent->path, &st)) return final && errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode) || st.st_uid || st.st_gid || (st.st_mode & 0022) ||
        st.st_ino != parent->inode) { errno = EACCES; return -1; }
    if (chmod(parent->path, 0700)) return -1;
    for (unsigned i = 0; i < 64; ++i) {
        char path[256], child[256], work[96];
        int found = runtime_entry(parent->path, parent->inode, path, &st);
        if (found < 0) return -1;
        if (!found) return final ? rmdir(parent->path) : chmod(parent->path, 0711);
        if (!S_ISDIR(st.st_mode)) { errno = EACCES; return -1; }
        const char *name = path + strlen(parent->path) + 1;
        if (!strcmp(name, "x11")) {
            /* The server's private directory is not a login scope. */
            if (st.st_uid || st.st_gid) { errno = EACCES; return -1; }
        } else if (*name == '.') {
            snprintf(work, sizeof(work), ".%lu", (unsigned long)st.st_ino);
            if (strcmp(work, name)) { errno = EACCES; return -1; }
        } else {
            char *end;
            long pid = strtol(name, &end, 10);
            /* A root-owned numeric directory can remain between mkdir and publication. */
            snprintf(work, sizeof(work), "%ld-%lu", pid, (unsigned long)st.st_ino);
            if (!*end && !st.st_uid && !st.st_gid) snprintf(work, sizeof(work), "%ld", pid);
            if (pid <= 1 || pid > 0x7fffffff || strcmp(name, work)) { errno = EACCES; return -1; }
            if (standalone && parent->revoked != pid) {
                if (revoke_session((pid_t)pid)) return -1;
                parent->revoked = (pid_t)pid;
            }
        }
        found = runtime_entry(path, st.st_ino, child, &st);
        if (found < 0) return -1;
        if (!found) {
            if (rmdir(path)) return -1;
        } else if (!S_ISDIR(st.st_mode)) {
            if (unlink(child)) return -1;
        } else {
            snprintf(work, sizeof(work), "%s/.%lu", parent->path, (unsigned long)st.st_ino);
            struct stat existing;
            if (!lstat(work, &existing)) { errno = EEXIST; return -1; }
            if (errno != ENOENT || rename(child, work)) return -1;
        }
    }
    return 1;
}

static inline int clean_session_parent(session_parent_t *parent, bool final) {
    int result;
    do { result = cleanup_batch(parent, final, false); } while (result > 0);
    return result;
}

static inline int check_runtime(const char *path, uid_t uid, gid_t gid, ino_t *inode) {
    struct stat st;
    if (lstat(path, &st)) return -1;
    if (!S_ISDIR(st.st_mode) || (st.st_mode & 07777) != 0700 || st.st_uid != uid ||
        st.st_gid != gid || (*inode && *inode != st.st_ino)) { errno = EACCES; return -1; }
    *inode = st.st_ino;
    return 0;
}

static inline bool login_home_valid(const struct passwd *pw) {
    struct stat st;
    char path[64];
    return pw && pw->pw_uid >= 1000 && pw->pw_name && pw->pw_dir &&
           snprintf(path, sizeof(path), "/home/%s", pw->pw_name) < (int)sizeof(path) &&
           !strcmp(path, pw->pw_dir) && !lstat(path, &st) && S_ISDIR(st.st_mode) &&
           (st.st_mode & 0722) == 0700 && st.st_uid == pw->pw_uid && st.st_gid == pw->pw_gid;
}

/* Xau wire format: big-endian FamilyLocal (256), hostname, display 0,
 * protocol and 128-bit cookie. Never match a remote display numbered 0. */
typedef struct { unsigned char bytes[320]; size_t length; } xauth_record_t;

static inline int authority_header(xauth_record_t *record) {
    static const unsigned char fields[] = {0, 1, '0', 0, 18,
        'M','I','T','-','M','A','G','I','C','-','C','O','O','K','I','E','-','1', 0, 16};
    char host[256];
    if (gethostname(host, sizeof(host)) || !*host) return -1;
    size_t n = strlen(host);
    record->bytes[0] = 1;
    record->bytes[1] = record->bytes[2] = 0;
    record->bytes[3] = (unsigned char)n;
    memcpy(record->bytes + 4, host, n);
    memcpy(record->bytes + 4 + n, fields, sizeof(fields));
    record->length = 4 + n + sizeof(fields) + 16;
    return 0;
}

static inline bool valid_authority(const struct stat *st, uid_t uid, gid_t gid, size_t length) {
    return S_ISREG(st->st_mode) && (st->st_mode & 07777) == 0600 &&
           st->st_uid == uid && st->st_gid == gid && st->st_size == (off_t)length;
}

/* Publish only inside a fresh, still supervisor-owned private directory. */
static inline int publish_authority(const char *path, const xauth_record_t *record, uid_t uid, gid_t gid) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    struct stat st;
    bool failed = write(fd, record->bytes, record->length) != (ssize_t)record->length ||
                  ((uid != geteuid() || gid != getegid()) && fchown(fd, uid, gid)) ||
                  fstat(fd, &st) || !valid_authority(&st, uid, gid, record->length);
    if (close(fd) || failed) { unlink(path); errno = EIO; return -1; }
    return 0;
}

static inline int read_authority(const char *src, uid_t uid, gid_t gid, xauth_record_t *record) {
    if (!getenv("XAUTHORITY") || strcmp(getenv("XAUTHORITY"), src)) { errno = EACCES; return -1; }
    int fd = open(src, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    unsigned char header[sizeof(record->bytes)];
    bool failed = authority_header(record) || fstat(fd, &st) || !valid_authority(&st, uid, gid, record->length) ||
                  read(fd, header, record->length - 16) != (ssize_t)record->length - 16 ||
                  memcmp(record->bytes, header, record->length - 16) ||
                  read(fd, record->bytes + record->length - 16, 16) != 16;
    if (close(fd) || failed) { errno = EACCES; return -1; }
    return 0;
}

static inline int handoff_authority(const session_parent_t *parent, const char *dst, uid_t uid, gid_t gid) {
    char src[96];
    ino_t inode = 0;
    snprintf(src, sizeof(src), "%s/x11", parent->path);
    if (check_runtime(src, 0, 0, &inode)) return -1;
    strcat(src, XAUTH_FILE);
    xauth_record_t record;
    if (read_authority(src, 0, 0, &record)) return -1;
    return publish_authority(dst, &record, uid, gid);
}

/* Called only in the process about to exec. The CLI already owns its tty;
 * the desktop must detach from the display manager's controlling terminal. */
static inline int prepare_login_environment(const struct passwd *pw, const session_parent_t *parent,
                                            bool desktop, bool live) {
    if (!pw || !pw->pw_name || !*pw->pw_name || !pw->pw_dir || *pw->pw_dir != '/' ||
        !pw->pw_shell || *pw->pw_shell != '/' || (!live && !login_home_valid(pw))) {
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
    char pending[96], runtime[128];
    ino_t inode = 0;
    snprintf(pending, sizeof(pending), "%s/%d", parent->path, getpid());
    if (mkdir(pending, 0700) || check_runtime(pending, 0, 0, &inode)) return -1;
    snprintf(runtime, sizeof(runtime), "%s-%lu", pending, (unsigned long)inode);
    char authority[160];
    snprintf(authority, sizeof(authority), "%s" XAUTH_FILE, runtime);
    if (rename(pending, runtime) || check_runtime(runtime, 0, 0, &inode) ||
        (desktop && handoff_authority(parent, authority, pw->pw_uid, pw->pw_gid)) ||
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

    const char *keys[] = {"TERM", "DISPLAY", "MESA_LOADER_DRIVER_OVERRIDE", "CROCUS_GEN8",
                          "LIBGL_ALWAYS_SOFTWARE", "GALLIUM_DRIVER", "WINDOWPATH"};
    char values[sizeof(keys) / sizeof(keys[0])][128];
    size_t count = desktop ? sizeof(keys) / sizeof(keys[0]) : 1;
    for (size_t i = 0; i < count; ++i) {
        const char *value = getenv(keys[i]);
        if (value && strlen(value) >= sizeof(values[i])) { errno = E2BIG; return -1; }
        strcpy(values[i], value ? value : "");
    }
    if (clearenv() || setenv("HOME", pw->pw_dir, 1)) return -1;
    for (size_t i = 0; i < count; ++i)
        if (*values[i] && setenv(keys[i], values[i], 1)) return -1;
    if (setenv("USER", pw->pw_name, 1) || setenv("LOGNAME", pw->pw_name, 1) ||
        setenv("SHELL", pw->pw_shell, 1) ||
        setenv("PATH", "/bin:/usr/bin:/usr/tbin:/usr/local/bin:/sbin:/usr/sbin", 1) ||
        setenv("ENV", "/etc/shrc", 1) || setenv("TERM", "xterm-256color", 0) ||
        setenv("COLORTERM", "truecolor", 1) || setenv("XDG_SESSION_TYPE", desktop ? "x11" : "tty", 1)) return -1;
    if (setenv("XDG_RUNTIME_DIR", runtime, 1)) return -1;
    if (desktop && (access(authority, R_OK) || setenv("XAUTHORITY", authority, 1) ||
                    setenv("XDG_CURRENT_DESKTOP", "SzpontOS", 1) ||
                    (live && setenv("SZPONT_LIVE_INSTALLER", "1", 1)))) return -1;
    return 0;
}

static inline int prepare_login_session_with_profile(const struct passwd *pw, const session_parent_t *parent,
                                                     bool desktop, bool live, bool system_only) {
    if (prepare_login_environment(pw, parent, desktop, live)) return -1;
    /* Skip even journal recovery for a one-off login. Its private config
     * lives under the verified runtime and is removed with the session. */
    if (system_only) return settings_system_session();
    /* Only profile errors may be retried, after the complete credential,
     * runtime and environment handoff. Never repeat setsid or handoff. */
    return settings_login(pw->pw_dir, desktop ? SETTINGS_GRAPHICAL : SETTINGS_CONSOLE);
}

static inline int prepare_login_session(const struct passwd *pw, const session_parent_t *parent,
                                        bool desktop, bool live) {
    return prepare_login_session_with_profile(pw, parent, desktop, live, false);
}

static inline int console_profile_repair(const char *home) {
    profile_repair_t repair;
    if (!profile_repair_load(&repair, home)) {
        fputs("Cannot safely repair session.conf. Check size, ownership and permissions.\n", stderr);
        return 0;
    }
    if (repair.good.version.filesystem) {
        int choice = settings_answer("Preview [l]ast successful login, [m]anual salvage or [c]ancel: ", "lmc");
        if (choice != 'l' && choice != 'm') return 0;
        repair.restore_good = choice == 'l';
    }
    fputs(repair.restore_good ? "Last successful login (complete profile):\n" : "Proposed session.conf:\n", stderr);
    for (int i = 0; i < PROFILE_COUNT; ++i)
        fprintf(stderr, "  %s=%s (%s)\n", profile_keys[i], repair.restore_good ? repair.preview[i] : repair.values[i],
                repair.restore_good ? "last good" : repair.recovered[i] ? "recovered" : "default");
    fprintf(stderr, "Private backup: ~/.config/szpontos/%s\n", repair.name);
    if (settings_answer("Back up and replace session.conf? [y]es or [c]ancel (default): ", "yc") != 'y') return 0;
    for (;;) {
        int state = profile_repair_save(&repair);
        if (state == SESSION_DURABLE) {
            fputs("Profile repaired. Reloading account settings.\n", stderr);
            return 0;
        }
        if (state == SESSION_CONFLICT) {
            fputs("Settings changed or are busy. Reloading account settings.\n", stderr);
            return 0;
        }
        if (state != SESSION_UNCERTAIN && state != SESSION_UNSYNCED) {
            fputs("Repair failed. Check disk space and permissions.\n", stderr);
            return 0;
        }
        if (!profile_needs_confirmation(&repair)) {
            fputs("Backup not confirmed. Profile left unchanged.\n", stderr);
            return 0;
        }
        if (settings_answer("Save unconfirmed. [r]etry verification without rewriting or [c]ancel login: ",
                            "rc") != 'r') return -1;
    }
}

/* All callers have established the account identity. startx creates its own
 * runtime later; su has no private runtime and passes NULL to forbid fallback. */
static inline int choose_console_profile_capture(const char *home, bool *system_profile, bool interactive,
                                                 session_update_t *activated) {
    if (activated) memset(activated, 0, sizeof(*activated));
    while (!system_profile || !*system_profile) {
        int result = settings_login_capture(home, SETTINGS_CONSOLE, activated);
        const char *reason;
        switch (result) {
        case SETTINGS_OK: return 0;
        case SETTINGS_BUSY: reason = "Settings save in progress; retry when it finishes"; break;
        case SETTINGS_CONFLICT: reason = "Conflicting account profile changes"; break;
        case SETTINGS_INVALID: reason = "Damaged settings journal"; break;
        case SETTINGS_BAD_PROFILE: reason = "Invalid or unsafe session.conf"; break;
        case SETTINGS_OWNER: reason = "Unsafe profile ownership or permissions"; break;
        case SETTINGS_IO: reason = "Account profile I/O error"; break;
        default:
            perror("Cannot activate account settings");
            return -1;
        }
        fprintf(stderr, "%s%s.\n", system_profile ? "" : "su: ", reason);
        if (!interactive || !isatty(STDIN_FILENO) || !isatty(STDERR_FILENO)) {
            if (system_profile) fputs("Retry later or use startx --system-profile -- CLIENT [ARGS...]\n", stderr);
            return -1;
        }
        const char *choices = system_profile ? "rsc" : "rc";
        if (result == SETTINGS_BAD_PROFILE) {
            fputs("[p]review profile repair, ", stderr);
            choices = system_profile ? "prsc" : "prc";
        } else if (system_profile && result == SETTINGS_CONFLICT) {
            fputs("[v]iew and resolve transaction, ", stderr);
            choices = "vrsc";
        }
        int choice = settings_answer(system_profile ?
            "[r]etry, [s]ystem settings for this session only, or [c]ancel (default): " :
            "[r]etry or [c]ancel (default): ", choices);
        if (choice == 'c') return -1;
        if (choice == 's' && system_profile) *system_profile = true;
        if (choice == 'v') settings_console_repair(home);
        if (choice == 'p' && console_profile_repair(home)) return -1;
    }
    return 0;
}

static inline int choose_console_profile(const char *home, bool *system_profile, bool interactive) {
    return choose_console_profile_capture(home, system_profile, interactive, NULL);
}

#ifdef __cplusplus
}
#endif
#endif
