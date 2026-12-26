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

#ifdef __cplusplus
extern "C" {
#endif

typedef struct { int repeat, acceleration, threshold; } session_input_t;

static inline session_input_t session_input_defaults(void) {
    session_input_t input = {1, 2, 4};
    return input;
}

/* Owned execve entries survive clearenv() and never alias a parent's environment. */
typedef struct {
    char lang[32], zone[32], layout[32];
    session_input_t input;
} session_settings_t;

enum {
    SESSION_LANG = 1u << 0, SESSION_ZONE = 1u << 1, SESSION_LAYOUT = 1u << 2,
    SESSION_REPEAT = 1u << 3, SESSION_ACCEL = 1u << 4, SESSION_THRESHOLD = 1u << 5
};

/* Compare values, not padding or bytes left after a shorter environment entry. */
static inline unsigned session_difference(const session_settings_t *a, const session_settings_t *b) {
    unsigned fields = 0;
    if (strcmp(a->lang, b->lang)) fields |= SESSION_LANG;
    if (strcmp(a->zone, b->zone)) fields |= SESSION_ZONE;
    if (strcmp(a->layout, b->layout)) fields |= SESSION_LAYOUT;
    if (a->input.repeat != b->input.repeat) fields |= SESSION_REPEAT;
    if (a->input.acceleration != b->input.acceleration) fields |= SESSION_ACCEL;
    if (a->input.threshold != b->input.threshold) fields |= SESSION_THRESHOLD;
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
    if (take & SESSION_ACCEL) merged->input.acceleration = draft->input.acceleration;
    if (take & SESSION_THRESHOLD) merged->input.threshold = draft->input.threshold;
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
    else if (!strcmp(key, "TZ") && (!strcmp(value, "UTC") || !strcmp(value, "Europe/Warsaw") ||
                                    !strcmp(value, ":/etc/localtime")))
        snprintf(s->zone, sizeof(s->zone), "TZ=%s", value);
    else if (!strcmp(key, "XKB_DEFAULT_LAYOUT") && (!strcmp(value, "us") || !strcmp(value, "pl")))
        snprintf(s->layout, sizeof(s->layout), "XKB_DEFAULT_LAYOUT=%s", value);
    else return 0;
    return 1;
}

static inline session_settings_t session_settings(int inherit) {
    session_settings_t s = {"", "", "", session_input_defaults()};
    if (inherit) {
        session_setting(&s, "LANG", getenv("LANG"));
        session_setting(&s, "TZ", getenv("TZ"));
        session_setting(&s, "XKB_DEFAULT_LAYOUT", getenv("XKB_DEFAULT_LAYOUT"));
        if (*s.lang && *s.zone && *s.layout) return s;
    }
    session_settings_t defaults = {"LANG=C.UTF-8", "TZ=:/etc/localtime", "XKB_DEFAULT_LAYOUT=us", s.input};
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
    session_settings_t s = {"", "", "", session_input_defaults()};
    unsigned seen = 0;
    const struct { const char *key; int *field; int min, max; } controls[] = {
        {"KEYBOARD_REPEAT", &s.input.repeat, 0, 1},
        {"POINTER_ACCEL", &s.input.acceleration, 1, 8},
        {"POINTER_THRESHOLD", &s.input.threshold, 0, 20}
    };
    for (char *line = data; *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        size_t n = strlen(line);
        if (n && line[n - 1] == '\r') line[n - 1] = 0;
        char *value = strchr(line, '=');
        if (!value) return -1;
        *value++ = 0;
        unsigned i = 0;
        while (i < 3 && strcmp(line, controls[i].key)) ++i;
        if (i < 3) {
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
    if (!*s.lang || !*s.zone || !*s.layout || (seen && seen != 7)) return -1;
    *out = s;
    return 0;
}

static inline int session_read_profile(const char *home, session_settings_t *out) {
    char path[256], data[256];
    if (session_profile_path(home, path, 0)) return -1;
    strcat(path, "/session.conf");
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    int valid = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 0022) &&
                st.st_size > 0 && st.st_size < (off_t)sizeof(data) && read(fd, data, sizeof(data)) == st.st_size;
    if (close(fd)) return -1;
    if (valid && !memchr(data, 0, st.st_size)) {
        data[st.st_size] = 0;
        if (!session_parse_profile(data, out)) return 0;
    }
    errno = EINVAL;
    return -1;
}

typedef struct { char path[256], temporary[256]; } session_update_t;

/* The directory inode remains stable across atomic replacements. Hold the
 * descriptor from the initial read through X11 verification and rename. */
static inline int session_lock_profile(const char *home, int operation) {
    char path[256];
    if (session_profile_path(home, path, operation == LOCK_EX)) return -1;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 || !flock(fd, operation | LOCK_NB)) return fd;
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

/* Finish all fallible data writes before changing the running X server. */
static inline int session_stage_profile(const char *home, const session_settings_t *s, session_update_t *update) {
    char data[256], check[256];
    session_settings_t parsed;
    int n = snprintf(data, sizeof(data), "%s\n%s\n%s\nKEYBOARD_REPEAT=%d\nPOINTER_ACCEL=%d\nPOINTER_THRESHOLD=%d\n",
                     s->lang, s->zone, s->layout, s->input.repeat, s->input.acceleration, s->input.threshold);
    if (n <= 0 || n >= (int)sizeof(data) || session_parse_profile(strcpy(check, data), &parsed)) {
        errno = EINVAL;
        return -1;
    }
    if (session_profile_path(home, update->path, 1)) return -1;
    strcat(update->path, "/session.conf");
    strcpy(update->temporary, update->path);
    strcat(update->temporary, ".XXXXXX");
    int fd = mkstemp(update->temporary);
    if (fd < 0) return -1;
    ssize_t written = write(fd, data, n);
    int error = written < 0 ? errno : written != n ? ENOSPC : fsync(fd) ? errno : 0;
    if (close(fd) && !error) error = errno;
    if (!error) return 0;
    unlink(update->temporary);
    errno = error;
    return -1;
}

static inline int session_commit_profile(const session_update_t *update) {
    if (!rename(update->temporary, update->path)) return 0;
    int error = errno;
    unlink(update->temporary);
    errno = error;
    return -1;
}

static inline int export_session_settings(const session_settings_t *s) {
    if (setenv("LANG", s->lang + sizeof("LANG=") - 1, 1) ||
        setenv("TZ", s->zone + sizeof("TZ=") - 1, 1) ||
        setenv("XKB_DEFAULT_LAYOUT", session_layout(s), 1)) return -1;
    return 0;
}

static inline int load_session_settings(void) {
    session_settings_t s = session_settings(1);
    if (export_session_settings(&s) || unsetenv("LC_ALL") || unsetenv("LC_TIME")) return -1;
    if (!setlocale(LC_ALL, "") && !setlocale(LC_ALL, getenv("LANG"))) return -1;
    tzset();
    return 0;
}

#ifdef __cplusplus
}
#endif
#endif
