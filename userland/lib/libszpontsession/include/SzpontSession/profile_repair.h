#ifndef SZPONT_PROFILE_REPAIR_H
#define SZPONT_PROFILE_REPAIR_H

#include <SzpontSession/profile_last_good.h>

#ifdef __cplusplus
extern "C" {
#endif

enum profile_field {
    PROFILE_LANGUAGE, PROFILE_LAYOUT, PROFILE_ZONE, PROFILE_REPEAT, PROFILE_DELAY,
    PROFILE_RATE, PROFILE_ACCEL, PROFILE_THRESHOLD, PROFILE_POWER, PROFILE_COUNT
};
static const char *const profile_keys[PROFILE_COUNT] = {
    "LANG", "XKB_DEFAULT_LAYOUT", "TZ", "KEYBOARD_REPEAT", "KEYBOARD_DELAY_MS",
    "KEYBOARD_RATE_HZ", "POINTER_ACCEL", "POINTER_THRESHOLD", "DPMS_OFF_MINUTES"
};

/* No descriptor is held between load, review and save. */
typedef struct {
    session_update_t source, backup;
    settings_journal_t journal;
    char lock_path[256], name[sizeof("session.conf.bak-") + 16];
    size_t length;
    char values[PROFILE_COUNT][52];
    int recovered[PROFILE_COUNT];
    profile_last_good_t good;
    char preview[PROFILE_COUNT][52];
    int restore_good;
} profile_repair_t;

static inline int profile_parse(const profile_repair_t *r, session_settings_t *out) {
    char text[256];
    size_t used = 0;
    for (int i = 0; i < PROFILE_COUNT; ++i) {
        int n = snprintf(text + used, sizeof(text) - used, "%s=%s\n", profile_keys[i], r->values[i]);
        if (n <= 0 || (size_t)n >= sizeof(text) - used) return 0;
        used += n;
    }
    return !session_parse_profile(text, out);
}

/* Validate each candidate in a complete record using the normal login parser. */
static inline int profile_select(profile_repair_t *r, int field, const char *value) {
    if (field < 0 || field >= PROFILE_COUNT || !*value || strpbrk(value, "\r\n")) return 0;
    if (field >= PROFILE_REPEAT) while (*value == '0' && value[1]) ++value;
    char old[sizeof(r->values[0])];
    if (strlen(value) >= sizeof(old)) return 0;
    strcpy(old, r->values[field]);
    strcpy(r->values[field], value);
    session_settings_t parsed;
    if (!profile_parse(r, &parsed)) {
        strcpy(r->values[field], old);
        return 0;
    }
    r->recovered[field] = 1;
    return 1;
}

static inline void profile_values(char values[PROFILE_COUNT][52], session_settings_t s) {
    strcpy(values[PROFILE_LANGUAGE], s.lang + 5);
    strcpy(values[PROFILE_LAYOUT], session_layout(&s));
    strcpy(values[PROFILE_ZONE], s.zone + 3);
    const int numbers[] = {s.input.repeat, s.input.delay_ms, s.input.rate_hz,
                           s.input.acceleration, s.input.threshold, s.dpms_minutes};
    for (int i = PROFILE_REPEAT; i < PROFILE_COUNT; ++i)
        snprintf(values[i], sizeof(values[i]), "%d", numbers[i - PROFILE_REPEAT]);
}

static inline int profile_salvage(profile_repair_t *r) {
    session_settings_t s = session_system_settings();
    profile_values(r->values, s);
    if (!profile_parse(r, &s)) strcpy(r->values[PROFILE_ZONE], "UTC");

    /* Split by byte offset so a NUL invalidates only its own line. Keep the
     * original intact for the backup, including CRLF and embedded zeros. */
    char bytes[sizeof(r->source.original)];
    memcpy(bytes, r->source.original, r->length + 1);
    const char *candidate[PROFILE_COUNT] = {NULL};
    unsigned seen = 0;
    for (size_t start = 0; start < r->length;) {
        size_t end = start;
        while (end < r->length && bytes[end] != '\n') ++end;
        char *line = bytes + start;
        size_t len = end - start;
        start = end + 1;
        if (len && line[len - 1] == '\r') --len;
        line[len] = 0;
        char *eq = (char *)memchr(line, '=', len);
        size_t keylen = eq ? (size_t)(eq - line) : len;
        for (int i = 0; i < PROFILE_COUNT; ++i) {
            if (strlen(profile_keys[i]) != keylen || memcmp(line, profile_keys[i], keylen)) continue;
            candidate[i] = !(seen & (1u << i)) && eq && !memchr(line, 0, len) ? eq + 1 : NULL;
            seen |= 1u << i;
            break;
        }
    }
    /* Resolve the zone first: the system zone may be unavailable. */
    if (candidate[PROFILE_ZONE]) profile_select(r, PROFILE_ZONE, candidate[PROFILE_ZONE]);
    for (int i = 0; i < PROFILE_COUNT; ++i)
        if (i != PROFILE_ZONE && candidate[i]) profile_select(r, i, candidate[i]);
    return profile_parse(r, &s);
}

static inline int profile_repair_load(profile_repair_t *r, const char *home) {
    memset(r, 0, sizeof(*r));
    char dir[256];
    if (getuid() != geteuid() || getgid() != getegid() || session_profile_path(home, dir, 0)) return 0;
    session_update_t *u = &r->source;
    strcpy(u->home, home);
    strcat(strcpy(u->path, dir), "/session.conf");
    strcat(strcpy(r->lock_path, dir), "/.settings.lock");
    int lock = session_lock_profile(home, LOCK_SH);
    if (lock < 0) return 0;
    struct stat st;
    settings_snapshot_t snap;
    int ok = !fversion(lock, &u->parent) && !session_attached(u) &&
             !lstat(u->path, &st) && profile_safe_file(&st) &&
             settings_capture(u->path, sizeof(u->original) - 1, &snap);
    if (ok) {
        u->base = snap.version;
        ok = snap.bytes && profile_safe_file(&snap.st) && session_matches(u, &u->base);
        if (ok) {
            r->length = snap.st.st_size;
            memcpy(u->original, snap.bytes, r->length);
        }
        free(snap.bytes);
    }
    if (ok && profile_good_read(u, &r->good) && r->good.version.filesystem)
        profile_values(r->preview, r->good.settings);
    close(lock);
    if (!ok) return 0;
    char check[sizeof(u->original)];
    session_settings_t valid;
    if (!memchr(u->original, 0, r->length) && !session_parse_profile(strcpy(check, u->original), &valid)) return 0;
    unsigned char random[16];
    if (getentropy(random, sizeof(random))) return 0;
    char *suffix = strcpy(r->name, "session.conf.bak-") + sizeof("session.conf.bak-") - 1;
    for (unsigned i = 0; i < sizeof(random); ++i) suffix[i] = "0123456789abcdef"[random[i] & 15];
    return profile_salvage(r);
}

static inline int profile_writer_current(const profile_repair_t *r) {
    return profile_lock_current(&r->journal, r->lock_path);
}

static inline int profile_unchanged(const profile_repair_t *r) {
    struct stat st;
    return profile_writer_current(r) && !lstat(r->source.path, &st) && profile_safe_file(&st) &&
           st.st_size == (off_t)r->length && session_matches(&r->source, &r->source.base);
}

static inline int profile_before_publish(void *ctx, const file_version_t *staged) {
    (void)staged;
    profile_repair_t *r = (profile_repair_t *)ctx;
    return profile_unchanged(r) && session_matches(&r->backup, &r->backup.published) &&
           (!r->restore_good || profile_good_current(&r->source, &r->good)) ? 0 : EAGAIN;
}

static inline int profile_needs_confirmation(const profile_repair_t *r) {
    return r->source.pending == SESSION_INSTALL || r->source.published.filesystem;
}

static inline int profile_confirm(session_update_t *u, int state) {
    return state == SESSION_UNSYNCED || state == SESSION_UNCERTAIN ? session_confirm_profile(u) : state;
}

static inline int profile_publish(profile_repair_t *r, const session_settings_t *settings) {
    session_update_t *u = &r->source, *b = &r->backup;
    file_version_t parent;
    if (fversion(u->dir, &parent) || !session_same_object(&u->parent, &parent)) return SESSION_CONFLICT;
    if (r->restore_good && !profile_good_current(u, &r->good)) return SESSION_CONFLICT;
    if (profile_needs_confirmation(r)) {
        if (!profile_writer_current(r) || !session_matches(b, &b->published)) return SESSION_CONFLICT;
        return session_confirm_profile(u);
    }
    if (!profile_unchanged(r)) return SESSION_CONFLICT;
    /* A missing baseline makes the private backup create-only. The profile
     * may only be replaced after both file and directory barriers succeed. */
    *b = *u;
    memset(&b->base, 0, sizeof(b->base));
    strcpy(strrchr(b->path, '/') + 1, r->name);
    b->publication = session_replace(b, u->original, r->length, &b->base, &b->published);
    int state = profile_confirm(b, b->publication);
    if (state != SESSION_DURABLE) return state;
    if (profile_before_publish(r, NULL)) return SESSION_CONFLICT;
    return profile_confirm(u, session_commit_checked(u, settings, profile_before_publish, r));
}

static inline int profile_repair_save(profile_repair_t *r) {
    session_settings_t settings;
    char dir[256];
    session_update_t *u = &r->source;
    if (r->restore_good) settings = r->good.settings;
    else if (!profile_parse(r, &settings)) return SESSION_NOT_PUBLISHED;
    if (session_profile_path(u->home, dir, 0) || session_attached(u)) return SESSION_CONFLICT;
    r->journal.lock = -1;
    int result = SESSION_CONFLICT;
    enum settings_result status = settings_open_profile(&r->journal, dir, u->home, 0);
    if (status == SETTINGS_OK) {
        u->dir = open(dir, O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
        if (u->dir >= 0) {
            if (!flock(u->dir, LOCK_EX | LOCK_NB)) result = profile_publish(r, &settings);
            close(u->dir);
            u->dir = r->backup.dir = -1;
        } else result = SESSION_NOT_PUBLISHED;
    } else if (status == SETTINGS_IO) result = SESSION_NOT_PUBLISHED;
    if (r->journal.lock >= 0) close(r->journal.lock);
    r->journal.lock = -1;
    return result;
}

#ifdef __cplusplus
}
#endif
#endif
