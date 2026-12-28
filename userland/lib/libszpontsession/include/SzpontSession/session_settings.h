#ifndef SESSION_SETTINGS_H
#define SESSION_SETTINGS_H
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <SzpontSession/zone_catalog.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct { int repeat, acceleration, threshold, delay_ms, rate_hz; } session_input_t;

enum { SESSION_DELAY_MIN = 100, SESSION_DELAY_MAX = 1500, SESSION_RATE_MIN = 2, SESSION_RATE_MAX = 40 };

/* XKB uses a whole number of milliseconds between successive repeats. */
static inline int session_repeat_interval(session_input_t input) {
    return input.rate_hz > 0 ? (1000 + input.rate_hz / 2) / input.rate_hz : 0;
}

static inline session_input_t session_input_defaults(void) {
    session_input_t input = {1, 2, 4, 500, 25};
    return input;
}

/* Zero disables automatic power-off. Keep the profile and UI choices in sync. */
enum { SESSION_DPMS_DEFAULT = 10 };
static const int session_dpms_minutes[] = {0, 1, 5, SESSION_DPMS_DEFAULT, 15, 30, 60};

static inline int session_dpms_index(int minutes) {
    for (unsigned i = 0; i < sizeof(session_dpms_minutes) / sizeof(session_dpms_minutes[0]); ++i)
        if (session_dpms_minutes[i] == minutes) return (int)i;
    return -1;
}

/* Owned execve entries survive clearenv() and never alias a parent's environment. */
typedef struct {
    char lang[32], zone[52], layout[32];
    session_input_t input;
    int dpms_minutes;
} session_settings_t;

enum {
    SESSION_LANG = 1u << 0, SESSION_ZONE = 1u << 1, SESSION_LAYOUT = 1u << 2,
    SESSION_REPEAT = 1u << 3, SESSION_ACCEL = 1u << 4, SESSION_THRESHOLD = 1u << 5,
    SESSION_DPMS = 1u << 6, SESSION_DELAY = 1u << 7, SESSION_RATE = 1u << 8
};

/* Compare values, not padding or bytes left after a shorter environment entry. */
static inline unsigned session_difference(const session_settings_t *a, const session_settings_t *b) {
    unsigned fields = 0;
    if (strcmp(a->lang, b->lang)) fields |= SESSION_LANG;
    if (strcmp(a->zone, b->zone)) fields |= SESSION_ZONE;
    if (strcmp(a->layout, b->layout)) fields |= SESSION_LAYOUT;
    if (a->input.repeat != b->input.repeat) fields |= SESSION_REPEAT;
    if (a->input.delay_ms != b->input.delay_ms) fields |= SESSION_DELAY;
    if (a->input.rate_hz != b->input.rate_hz) fields |= SESSION_RATE;
    if (a->input.acceleration != b->input.acceleration) fields |= SESSION_ACCEL;
    if (a->input.threshold != b->input.threshold) fields |= SESSION_THRESHOLD;
    if (a->dpms_minutes != b->dpms_minutes) fields |= SESSION_DPMS;
    return fields;
}

/* Caller holds the profile lock. Choices apply only to the external values
 * actually shown; a later edit to one of them needs a fresh decision. */
typedef struct {
    session_settings_t reviewed;
    unsigned local, external;
} session_choices_t;

static inline unsigned session_merge_profile(const session_settings_t *base, const session_settings_t *draft,
                                             const session_settings_t *current, session_choices_t *choices,
                                             session_settings_t *merged) {
    unsigned edited = session_difference(base, draft);
    unsigned conflicts = edited & session_difference(base, current) & session_difference(draft, current);
    unsigned valid = conflicts & ~session_difference(&choices->reviewed, current);
    choices->local &= valid;
    choices->external &= valid;
    choices->reviewed = *current;
    unsigned take = (edited & ~conflicts) | choices->local;
    *merged = *current;
    if (take & SESSION_LANG) strcpy(merged->lang, draft->lang);
    if (take & SESSION_ZONE) strcpy(merged->zone, draft->zone);
    if (take & SESSION_LAYOUT) strcpy(merged->layout, draft->layout);
    if (take & SESSION_REPEAT) merged->input.repeat = draft->input.repeat;
    if (take & SESSION_DELAY) merged->input.delay_ms = draft->input.delay_ms;
    if (take & SESSION_RATE) merged->input.rate_hz = draft->input.rate_hz;
    if (take & SESSION_ACCEL) merged->input.acceleration = draft->input.acceleration;
    if (take & SESSION_THRESHOLD) merged->input.threshold = draft->input.threshold;
    if (take & SESSION_DPMS) merged->dpms_minutes = draft->dpms_minutes;
    return conflicts & ~(choices->local | choices->external);
}

static inline const char *session_layout(const session_settings_t *s) {
    return s->layout + sizeof("XKB_DEFAULT_LAYOUT=") - 1;
}

static inline int session_setting(session_settings_t *s, const char *key, const char *value) {
    if (!value) return 0;
    if (!strcmp(key, "LANG") && (!strcmp(value, "C.UTF-8") || !strcmp(value, "pl_PL.UTF-8") ||
                                 !strcmp(value, "en_US.UTF-8")))
        snprintf(s->lang, sizeof(s->lang), "LANG=%s", value);
    else if (!strcmp(key, "TZ") && (!strcmp(value, ":/etc/localtime") ? zone_system_available() : zone_available("", value)))
        snprintf(s->zone, sizeof(s->zone), "TZ=%s", value);
    else if (!strcmp(key, "XKB_DEFAULT_LAYOUT") && (!strcmp(value, "us") || !strcmp(value, "pl")))
        snprintf(s->layout, sizeof(s->layout), "XKB_DEFAULT_LAYOUT=%s", value);
    else return 0;
    return 1;
}

/* Overlay only runtime snapshots. Profile readers, editors and recovery must
 * always see the actual stored values, including during a temporary login. */
#define SESSION_LANG_ENV "SZPONT_SESSION_LANG"
#define SESSION_LAYOUT_ENV "SZPONT_SESSION_LAYOUT"
#define SESSION_ZONE_ENV "SZPONT_SESSION_ZONE"
static inline void session_apply_overrides(session_settings_t *s) {
    session_setting(s, "LANG", getenv(SESSION_LANG_ENV));
    session_setting(s, "XKB_DEFAULT_LAYOUT", getenv(SESSION_LAYOUT_ENV));
    session_setting(s, "TZ", getenv(SESSION_ZONE_ENV));
}

static inline session_settings_t session_system_settings(void) {
    session_settings_t defaults = {"LANG=C.UTF-8", "TZ=:/etc/localtime", "XKB_DEFAULT_LAYOUT=us",
                                   session_input_defaults(), SESSION_DPMS_DEFAULT};
    FILE *file = fopen("/etc/environment", "r");
    if (file) {
        char line[128];
        int c;
        do {
            size_t n = 0;
            while ((c = fgetc(file)) != EOF && c != '\n') {
                /* Reject the whole record on overflow or embedded NUL. */
                if (!c) n = sizeof(line);
                else if (n < sizeof(line)) line[n++] = (char)c;
            }
            if (n >= sizeof(line) || ferror(file)) continue;
            if (n && line[n - 1] == '\r') --n;
            line[n] = 0;
            char *value = strchr(line, '=');
            if (!value) continue;
            *value++ = 0;
            session_setting(&defaults, line, value);
        } while (c != EOF);
        fclose(file);
    }
    return defaults;
}

/* Only callers continuing an existing session may inherit individual fields. */
static inline session_settings_t session_settings(int inherit) {
    if (!inherit) return session_system_settings();
    session_settings_t s = {"", "", "", session_input_defaults(), SESSION_DPMS_DEFAULT};
    session_setting(&s, "LANG", getenv("LANG"));
    session_setting(&s, "TZ", getenv("TZ"));
    session_setting(&s, "XKB_DEFAULT_LAYOUT", getenv("XKB_DEFAULT_LAYOUT"));
    if (*s.lang && *s.zone && *s.layout) return s;
    session_settings_t defaults = session_system_settings();
    if (!*s.lang) strcpy(s.lang, defaults.lang);
    if (!*s.zone) strcpy(s.zone, defaults.zone);
    if (!*s.layout) strcpy(s.layout, defaults.layout);
    return s;
}

/* A profile is one complete record. Never merge a torn or invalid file with
 * inherited settings, and never follow a link into another account. */
static inline int session_profile_path(const char *home, char path[256], int create) {
    if (!home || *home != '/' || strlen(home) > 200) { errno = EINVAL; return -1; }
    strcpy(path, home);
    const char *parts[] = {"", "/.config", "/szpontos"};
    for (unsigned i = 0; i < 3; ++i) {
        strcat(path, parts[i]);
        if (create && i && mkdir(path, 0700) && errno != EEXIST) return -1;
        struct stat st;
        if (lstat(path, &st)) return -1;
        if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022)) {
            errno = EACCES;
            return -1;
        }
    }
    return 0;
}

static inline int session_parse_profile(char *data, session_settings_t *out) {
    session_settings_t s = {"", "", "", session_input_defaults(), SESSION_DPMS_DEFAULT};
    unsigned seen = 0;
    const struct { const char *key; int *field; int min, max; } controls[] = {
        {"KEYBOARD_REPEAT", &s.input.repeat, 0, 1},
        {"POINTER_ACCEL", &s.input.acceleration, 1, 8},
        {"POINTER_THRESHOLD", &s.input.threshold, 0, 20},
        {"DPMS_OFF_MINUTES", &s.dpms_minutes, 0, 65535 / 60},
        {"KEYBOARD_DELAY_MS", &s.input.delay_ms, SESSION_DELAY_MIN, SESSION_DELAY_MAX},
        {"KEYBOARD_RATE_HZ", &s.input.rate_hz, SESSION_RATE_MIN, SESSION_RATE_MAX}
    };
    const unsigned count = sizeof(controls) / sizeof(controls[0]);
    for (char *line = data; *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        size_t n = strlen(line);
        if (n && line[n - 1] == '\r') line[n - 1] = 0;
        char *value = strchr(line, '=');
        if (!value) return -1;
        *value++ = 0;
        unsigned i = 0;
        while (i < count && strcmp(line, controls[i].key)) ++i;
        if (i < count) {
            if ((seen & (1u << i)) || !*value) return -1;
            int number = 0;
            for (; *value; ++value) {
                if (*value < '0' || *value > '9') return -1;
                number = number * 10 + (*value - '0');
                if (number > controls[i].max) return -1;
            }
            if (number < controls[i].min) return -1;
            *controls[i].field = number;
            seen |= 1u << i;
        } else if ((!strcmp(line, "LANG") && *s.lang) || (!strcmp(line, "TZ") && *s.zone) ||
                   (!strcmp(line, "XKB_DEFAULT_LAYOUT") && *s.layout) || !session_setting(&s, line, value)) return -1;
        if (!next) break;
        line = next;
    }
    /* Complete legacy records: region alone, input trio, or trio plus DPMS. */
    if (!*s.lang || !*s.zone || !*s.layout || (seen && seen != 7 && seen != 15 && seen != (1u << count) - 1) ||
        session_dpms_index(s.dpms_minutes) < 0) return -1;
    *out = s;
    return 0;
}

#define SESSION_RETRY(call) ({ int rc_; do { rc_ = (call); } while (rc_ < 0 && errno == EINTR); rc_; })

enum session_publication {
    SESSION_DURABLE = 0, SESSION_NOT_PUBLISHED = -1, SESSION_UNSYNCED = -2,
    SESSION_CONFLICT = -3, SESSION_UNCERTAIN = -4
};

enum session_pending { SESSION_IDLE, SESSION_INSTALL, SESSION_RESTORE, SESSION_REMOVE };

typedef struct {
    int dir; /* borrowed from the lock owner */
    char home[201], path[256], original[256];
    file_version_t parent, base, published, staged;
    char temp[256], requested[256];
    mode_t original_mode;
    int publication, undo_applied;
    enum session_pending pending;
} session_update_t;

static inline int session_same_object(const file_version_t *a, const file_version_t *b) {
    return a->filesystem && a->filesystem == b->filesystem && a->inode == b->inode && a->generation == b->generation;
}

static inline int session_same_version(const file_version_t *a, const file_version_t *b) {
    return (!a->filesystem && !b->filesystem) || (session_same_object(a, b) && a->changes == b->changes);
}

static inline int session_attached(const session_update_t *u) {
    char dir[256];
    file_version_t now;
    if (session_profile_path(u->home, dir, 0) || SESSION_RETRY(szpont_lversion(dir, &now))) return -1;
    if (session_same_object(&u->parent, &now)) return 0;
    errno = EAGAIN;
    return -1;
}

static inline int session_matches(const session_update_t *u, const file_version_t *expected) {
    file_version_t now;
    if (session_attached(u)) return 0;
    if (SESSION_RETRY(szpont_lversion(u->path, &now))) return !expected->filesystem && errno == ENOENT;
    return session_same_object(expected, &now) && expected->changes == now.changes;
}

/* Missing is an explicit create-only baseline. Keep the exact bytes for undo,
 * including legacy profiles without input fields. */
static inline int session_begin_profile(const char *home, int dir, session_update_t *u, session_settings_t *out) {
    memset(u, 0, sizeof(*u));
    u->publication = SESSION_NOT_PUBLISHED;
    u->dir = dir;
    if (session_profile_path(home, u->path, 0) || SESSION_RETRY(fversion(dir, &u->parent))) return -1;
    strcpy(u->home, home);
    strcat(u->path, "/session.conf");
    if (session_attached(u)) return -1;
    int fd = SESSION_RETRY(openat(dir, "session.conf", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (fd < 0) {
        if (errno != ENOENT) return -1;
        if (session_matches(u, &u->base)) return 0;
        errno = EAGAIN;
        return -1;
    }
    struct stat st;
    int error = 0;
    if (SESSION_RETRY(fversion(fd, &u->base)) || SESSION_RETRY(fstat(fd, &st))) error = errno;
    else if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022) ||
             st.st_size <= 0 || st.st_size >= (off_t)sizeof(u->original)) error = EINVAL;
    for (size_t pos = 0; !error && pos < (size_t)st.st_size;) {
        ssize_t n = read(fd, u->original + pos, st.st_size - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { error = n ? errno : EIO; break; }
        pos += n;
    }
    if (close(fd) && !error) error = errno;
    if (!error && !session_matches(u, &u->base)) error = EAGAIN;
    char data[256];
    if (!error && (memchr(u->original, 0, st.st_size) || session_parse_profile(strcpy(data, u->original), out)))
        error = EINVAL;
    if (!error) { u->original_mode = st.st_mode & 0777; return 0; }
    errno = error;
    return -1;
}

static inline int session_read_profile(const char *home, session_settings_t *out) {
    char path[256];
    if (session_profile_path(home, path, 0)) return -1;
    int dir = SESSION_RETRY(open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (dir < 0) return -1;
    session_update_t u;
    int error = session_begin_profile(home, dir, &u, out) ? errno : u.base.filesystem ? 0 : ENOENT;
    close(dir);
    if (!error) return 0;
    errno = error;
    return -1;
}

/* The directory inode remains stable across atomic replacements. Hold the
 * descriptor from the initial read through X11 verification and rename. */
static inline int session_lock_profile(const char *home, int operation) {
    char path[256];
    if (session_profile_path(home, path, operation == LOCK_EX)) return -1;
    int fd = SESSION_RETRY(open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (fd < 0 || !SESSION_RETRY(flock(fd, operation | LOCK_NB))) return fd;
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

static inline int session_probe_name(const char *path, file_version_t *v) {
    if (!SESSION_RETRY(szpont_lversion(path, v))) return 0;
    if (errno != ENOENT) return -1;
    memset(v, 0, sizeof(*v));
    return 0;
}

static inline int session_directory_error(void) {
    return errno == EAGAIN || errno == ENOENT || errno == ENOTDIR || errno == EACCES
        ? SESSION_CONFLICT : SESSION_UNCERTAIN;
}

/* Observe both names within one directory revision. A missing source alone
 * proves nothing about a rename. For a checked unlink it is the desired state. */
static inline int session_reconcile(const session_update_t *u, const char *from,
                                    const file_version_t *source, const file_version_t *target) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        file_version_t parent, end, src, dst;
        unsigned long epoch = szpont_tree_epoch();
        if (session_attached(u)) return session_directory_error();
        if (SESSION_RETRY(fversion(u->dir, &parent)) || session_probe_name(from, &src) ||
            (target && session_probe_name(u->path, &dst)) || SESSION_RETRY(fversion(u->dir, &end)))
            return SESSION_UNCERTAIN;
        if (!session_same_object(&parent, &u->parent)) { errno = EAGAIN; return SESSION_CONFLICT; }
        if (session_attached(u)) return session_directory_error();
        if (!session_same_version(&parent, &end) || epoch != szpont_tree_epoch()) continue;
        if (!target) {
            if (!src.filesystem) return SESSION_UNSYNCED;
            if (session_same_version(&src, source)) return SESSION_NOT_PUBLISHED;
        } else if (session_same_version(&dst, source)) {
            /* Another creator can reuse the temporary name after rename.
             * Never remove that sibling. Two links to our inode are ambiguous. */
            if (!session_same_object(&src, source)) return SESSION_UNSYNCED;
            errno = EIO;
            return SESSION_UNCERTAIN;
        } else if (!src.filesystem) {
            if (dst.filesystem && !session_same_version(&dst, target)) { errno = EAGAIN; return SESSION_CONFLICT; }
            errno = EIO;
            return SESSION_UNCERTAIN;
        } else if (session_same_version(&src, source) && session_same_version(&dst, target))
            return SESSION_NOT_PUBLISHED;
        errno = EAGAIN;
        return SESSION_CONFLICT;
    }
    errno = EAGAIN;
    return SESSION_UNCERTAIN;
}

/* Never retry a named operation, even on EINTR, without proving that both
 * original names still hold. The kernel checks the parent and epoch atomically. */
static inline int session_publish(const session_update_t *u, const char *from, const file_version_t *source,
                                  const file_version_t *target) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        unsigned long epoch = szpont_tree_epoch();
        file_version_t parent;
        if (session_attached(u)) return session_directory_error();
        if (SESSION_RETRY(fversion(u->dir, &parent))) return SESSION_UNCERTAIN;
        if (!session_same_object(&parent, &u->parent)) { errno = EAGAIN; return SESSION_CONFLICT; }
        int rc = szpont_publish_sibling(from, target ? u->path : NULL, source,
                target && target->filesystem ? target : NULL, &parent, epoch);
        int error = rc ? errno : EIO;
        int state = session_reconcile(u, from, source, target);
        if (state == SESSION_UNCERTAIN) state = session_reconcile(u, from, source, target);
        if (state != SESSION_NOT_PUBLISHED) return state;
        if (!rc) { errno = EIO; return SESSION_UNCERTAIN; }
        errno = error;
        if (error != EINTR && (error != EAGAIN || epoch == szpont_tree_epoch())) return state;
    }
    return SESSION_NOT_PUBLISHED;
}

static inline int session_check_profile(const session_update_t *u, const file_version_t *expected) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        file_version_t parent, now, end;
        if (session_attached(u)) return session_directory_error();
        if (SESSION_RETRY(fversion(u->dir, &parent)) || session_probe_name(u->path, &now) ||
            SESSION_RETRY(fversion(u->dir, &end))) return SESSION_UNCERTAIN;
        if (session_attached(u)) return session_directory_error();
        if (!session_same_version(&parent, &end)) continue;
        if (session_same_object(&parent, &u->parent) && session_same_version(&now, expected)) return 0;
        errno = EAGAIN;
        return SESSION_CONFLICT;
    }
    errno = EAGAIN;
    return SESSION_UNCERTAIN;
}

/* A retry is only a barrier on the original descriptor, never another rename. */
static inline int session_sync_profile(const session_update_t *u, const file_version_t *expected) {
    int state = session_check_profile(u, expected);
    if (state) return state;
    int error = SESSION_RETRY(fsync(u->dir)) ? errno : 0;
    state = session_check_profile(u, expected);
    if (state) return state;
    if (!error) return SESSION_DURABLE;
    errno = error;
    return SESSION_UNSYNCED;
}

typedef int (*session_before_publish_t)(void *, const file_version_t *);

/* Keep the operation and its witnesses intact across failed probes. Only a
 * confirmed move changes the version used for subsequent directory barriers. */
static inline int session_finish_pending(session_update_t *u, int state) {
    enum session_pending op = u->pending;
    if (state == SESSION_UNCERTAIN) return state;
    u->pending = SESSION_IDLE;
    if (state != SESSION_UNSYNCED) {
        int error = errno;
        if (op != SESSION_REMOVE && (state == SESSION_NOT_PUBLISHED || state == SESSION_CONFLICT))
            session_publish(u, u->temp, &u->staged, NULL);
        errno = error;
        return state;
    }
    if (op == SESSION_INSTALL) {
        u->published = u->staged;
        return session_sync_profile(u, &u->published);
    }
    if (op == SESSION_RESTORE) u->base = u->staged;
    u->undo_applied = 1;
    return session_sync_profile(u, &u->base);
}

static inline int session_resolve_pending(session_update_t *u) {
    int state;
    if (u->pending == SESSION_REMOVE)
        state = session_reconcile(u, u->path, &u->published, NULL);
    else
        state = session_reconcile(u, u->temp, &u->staged,
                                  u->pending == SESSION_INSTALL ? &u->base : &u->published);
    if (state == SESSION_NOT_PUBLISHED) errno = EIO;
    return session_finish_pending(u, state);
}

static inline int session_replace_checked(session_update_t *u, const char *data, size_t len,
                                          const file_version_t *target, file_version_t *result,
                                          session_before_publish_t before, void *context) {
    if (u->pending != SESSION_IDLE) { errno = EBUSY; return SESSION_UNCERTAIN; }
    if (session_attached(u)) return session_directory_error();
    char *temp = u->temp;
    strcpy(temp, u->path);
    char *leaf = strrchr(temp, '/') + 1;
    int fd = -1;
    for (int attempt = 0; attempt < 32; ++attempt) {
        unsigned char random[16];
        if (SESSION_RETRY(getentropy(random, sizeof(random)))) return -1;
        char *suffix = strcpy(leaf, ".session-") + sizeof(".session-") - 1;
        for (unsigned i = 0; i < sizeof(random); ++i) suffix[i] = "0123456789abcdef"[random[i] & 15];
        suffix[sizeof(random)] = 0;
        fd = SESSION_RETRY(openat(u->dir, leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) return -1;
    int error = 0;
    for (size_t pos = 0; pos < len;) {
        ssize_t n = write(fd, data + pos, len - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { error = n ? errno : EIO; break; }
        pos += n;
    }
    if (!error && result == &u->base && fchmod(fd, u->original_mode)) error = errno;
    if (!error && SESSION_RETRY(fsync(fd))) error = errno;
    file_version_t staged;
    int known = !SESSION_RETRY(fversion(fd, &staged));
    if (!known && !error) error = errno;
    if (close(fd) && !error) error = errno;
    int state = SESSION_NOT_PUBLISHED;
    if (!error && before) {
        error = before(context, &staged);
        if (error == EAGAIN) state = SESSION_CONFLICT;
    }
    if (error) {
        if (known) session_publish(u, temp, &staged, NULL);
        errno = error;
        return state;
    }
    u->staged = staged;
    u->pending = result == &u->base ? SESSION_RESTORE : SESSION_INSTALL;
    state = session_finish_pending(u, session_publish(u, temp, &staged, target));
    if (state == SESSION_DURABLE || state == SESSION_UNSYNCED) *result = staged;
    return state;
}

static inline int session_replace(session_update_t *u, const char *data, size_t len,
                                  const file_version_t *target, file_version_t *result) {
    return session_replace_checked(u, data, len, target, result, NULL, NULL);
}

/* Retry observation or fsync only. In particular, do not record a second
 * journal entry or replace a newer profile after a lost syscall result. */
static inline int session_confirm_profile(session_update_t *u) {
    if (u->undo_applied || u->pending == SESSION_RESTORE || u->pending == SESSION_REMOVE) {
        errno = EBUSY;
        return SESSION_CONFLICT;
    }
    if (u->pending == SESSION_INSTALL) u->publication = session_resolve_pending(u);
    else if (u->published.filesystem && u->publication != SESSION_CONFLICT)
        u->publication = session_sync_profile(u, &u->published);
    return u->publication;
}

static inline int session_commit_checked(session_update_t *update, const session_settings_t *s,
                                         session_before_publish_t before, void *context) {
    char data[256], check[256];
    session_settings_t parsed;
    int n = snprintf(data, sizeof(data), "%s\n%s\n%s\nKEYBOARD_REPEAT=%d\nPOINTER_ACCEL=%d\nPOINTER_THRESHOLD=%d\n"
                     "DPMS_OFF_MINUTES=%d\nKEYBOARD_DELAY_MS=%d\nKEYBOARD_RATE_HZ=%d\n",
                     s->lang, s->zone, s->layout, s->input.repeat, s->input.acceleration, s->input.threshold,
                     s->dpms_minutes, s->input.delay_ms, s->input.rate_hz);
    if (n <= 0 || n >= (int)sizeof(data) || session_parse_profile(strcpy(check, data), &parsed)) {
        errno = EINVAL;
        return -1;
    }
    if (update->published.filesystem || update->pending != SESSION_IDLE) {
        if (strcmp(data, update->requested)) { errno = EBUSY; return SESSION_CONFLICT; }
        return session_confirm_profile(update);
    }
    strcpy(update->requested, data);
    update->publication = session_replace_checked(update, data, n, &update->base, &update->published, before, context);
    return update->publication;
}

static inline int session_commit_profile(session_update_t *update, const session_settings_t *s) {
    return session_commit_checked(update, s, NULL, NULL);
}

static inline int session_rollback_profile(session_update_t *u) {
    if (u->undo_applied) return session_sync_profile(u, &u->base);
    if (u->pending == SESSION_RESTORE || u->pending == SESSION_REMOVE) return session_resolve_pending(u);
    if (u->pending == SESSION_INSTALL) session_confirm_profile(u);
    if (!u->published.filesystem) {
        if (u->publication == SESSION_NOT_PUBLISHED) return session_check_profile(u, &u->base);
        if (u->publication == SESSION_CONFLICT) errno = EAGAIN;
        return u->publication;
    }
    int check = session_check_profile(u, &u->published);
    if (check) return check;
    if (u->base.filesystem)
        return session_replace(u, u->original, strlen(u->original), &u->published, &u->base);
    u->pending = SESSION_REMOVE;
    return session_finish_pending(u, session_publish(u, u->path, &u->published, NULL));
}

#undef SESSION_RETRY

static inline int export_session_settings(const session_settings_t *s) {
    /* LANG must select every category, both here and after exec. */
    static const char *const overrides[] = {
        "LC_ALL", "LC_CTYPE", "LC_NUMERIC", "LC_TIME", "LC_COLLATE", "LC_MONETARY", "LC_MESSAGES",
        "LC_PAPER", "LC_NAME", "LC_ADDRESS", "LC_TELEPHONE", "LC_MEASUREMENT", "LC_IDENTIFICATION", "LANGUAGE"
    };
    for (size_t i = 0; i < sizeof(overrides) / sizeof(overrides[0]); ++i)
        if (unsetenv(overrides[i])) return -1;
    if (setenv("LANG", s->lang + sizeof("LANG=") - 1, 1) ||
        setenv("TZ", s->zone + sizeof("TZ=") - 1, 1) ||
        setenv("XKB_DEFAULT_LAYOUT", session_layout(s), 1)) return -1;
    return 0;
}

static inline int activate_session_settings(const session_settings_t *s) {
    if (export_session_settings(s)) return -1;
    if (!setlocale(LC_ALL, "")) { errno = EINVAL; return -1; }
    tzset();
    return 0;
}

static inline int load_system_session_settings(void) {
    session_settings_t s = session_system_settings();
    return activate_session_settings(&s);
}

static inline int session_system_only(void) {
    const char *mode = getenv("SZPONT_SYSTEM_ONLY");
    return mode && !strcmp(mode, "1");
}

/* Read as the target user. A missing or rejected profile replaces the whole
 * region with system defaults, even in a long-lived terminal process. */
static inline int load_account_session_settings(const char *home) {
    if (session_system_only()) return load_system_session_settings();
    session_settings_t s;
    if (session_read_profile(home, &s)) return load_system_session_settings();
    return activate_session_settings(&s);
}

static inline int load_session_settings(void) {
    session_settings_t s = session_settings(1);
    return activate_session_settings(&s);
}

#ifdef __cplusplus
}
#endif
#endif
