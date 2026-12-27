#ifndef SZPONT_PROFILE_LAST_GOOD_H
#define SZPONT_PROFILE_LAST_GOOD_H

#include <SzpontSession/settings_recovery.h>
#include <SzpontSession/desktop_ready.h>
#include <signal.h>
#include <sys/wait.h>

#ifdef __cplusplus
extern "C" {
#endif

/* This is a complete, normalized login record, never a session.conf.bak-*
 * salvage candidate. File versions are mount-local and only used in memory. */
typedef struct {
    file_version_t version;
    session_settings_t settings;
} profile_last_good_t;

static inline int profile_safe_file(const struct stat *st) {
    return S_ISREG(st->st_mode) && st->st_uid == geteuid() && !(st->st_mode & 0022) && st->st_nlink == 1;
}

static inline void profile_good_path(const session_update_t *source, char path[256]) {
    strcpy(path, source->path);
    strcpy(strrchr(path, '/') + 1, ".session.last-good");
}

static inline int profile_good_encode(const session_settings_t *s, char record[320]) {
    char body[256];
    int n = snprintf(body, sizeof(body), "%s\n%s\n%s\nKEYBOARD_REPEAT=%d\nKEYBOARD_DELAY_MS=%d\n"
                     "KEYBOARD_RATE_HZ=%d\nPOINTER_ACCEL=%d\nPOINTER_THRESHOLD=%d\nDPMS_OFF_MINUTES=%d\n",
                     s->lang, s->layout, s->zone, s->input.repeat, s->input.delay_ms, s->input.rate_hz,
                     s->input.acceleration, s->input.threshold, s->dpms_minutes);
    if (n <= 0 || n >= (int)sizeof(body)) return 0;
    n = snprintf(record, 320, "SZPONT-REGION-1 %lu %lu\n%s", (unsigned long)geteuid(),
                 (unsigned long)settings_hash(body, n), body);
    return n > 0 && n < 320 ? n : 0;
}

/* Success with a zero version means create-only. Unknown versions and unsafe
 * files are neither offered for restoration nor overwritten by older clients. */
static inline int profile_good_read(const session_update_t *source, profile_last_good_t *good) {
    char path[256], canonical[320];
    profile_good_path(source, path);
    settings_snapshot_t snap;
    memset(good, 0, sizeof(*good));
    struct stat st;
    if (session_attached(source)) return 0;
    if (lstat(path, &st)) return errno == ENOENT && settings_matches(path, &good->version);
    if (!profile_safe_file(&st) || (st.st_mode & 07777) != 0600 ||
        !settings_capture(path, sizeof(canonical) - 1, &snap)) return 0;
    if (!snap.bytes) return 0;
    snap.bytes[snap.st.st_size] = 0;
    const char *body = strchr(snap.bytes, '\n');
    char parsed[256];
    int ok = profile_safe_file(&snap.st) && (snap.st.st_mode & 07777) == 0600 && body &&
             strlen(body + 1) < sizeof(parsed) && !session_parse_profile(strcpy(parsed, body + 1), &good->settings) &&
             profile_good_encode(&good->settings, canonical) == snap.st.st_size &&
             !memcmp(canonical, snap.bytes, snap.st.st_size) && !session_attached(source);
    if (ok) good->version = snap.version;
    free(snap.bytes);
    return ok;
}

static inline int profile_good_current(const session_update_t *source, const profile_last_good_t *good) {
    char path[256];
    struct stat st;
    profile_good_path(source, path);
    return good->version.filesystem && !lstat(path, &st) && profile_safe_file(&st) &&
           (st.st_mode & 07777) == 0600 && settings_matches(path, &good->version);
}

typedef struct {
    const session_update_t *source;
    settings_journal_t journal;
    char lock_path[256];
} profile_good_guard_t;

static inline int profile_lock_current(const settings_journal_t *journal, const char *lock_path) {
    file_version_t held, missing;
    memset(&missing, 0, sizeof(missing));
    return !fversion(journal->lock, &held) && settings_matches(lock_path, &held) &&
           settings_matches(journal->active, &missing) && settings_matches(journal->committed, &missing);
}

static inline int profile_good_check(void *context, const file_version_t *staged) {
    (void)staged;
    profile_good_guard_t *g = (profile_good_guard_t *)context;
    struct stat st;
    return profile_lock_current(&g->journal, g->lock_path) &&
           !lstat(g->source->path, &st) && profile_safe_file(&st) &&
           session_matches(g->source, &g->source->base) ? 0 : EAGAIN;
}

static inline int profile_good_save(const session_update_t *source, const file_version_t *baseline,
                                    const char *record, size_t length) {
    char dir[256];
    if (session_profile_path(source->home, dir, 0) || session_attached(source)) return SESSION_CONFLICT;
    profile_good_guard_t guard;
    guard.source = source;
    guard.journal.lock = -1;
    strcat(strcpy(guard.lock_path, dir), "/.settings.lock");
    int state = SESSION_CONFLICT;
    if (settings_open_profile(&guard.journal, dir, source->home, 0) == SETTINGS_OK) {
        session_update_t target = *source;
        profile_good_path(source, target.path);
        target.base = *baseline;
        target.dir = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (target.dir >= 0) {
            file_version_t parent;
            if (!flock(target.dir, LOCK_EX | LOCK_NB) && !fversion(target.dir, &parent) &&
                session_same_object(&source->parent, &parent) && !profile_good_check(&guard, NULL) &&
                session_matches(&target, baseline)) {
                target.publication = session_replace_checked(&target, record, length, &target.base,
                                        &target.published, profile_good_check, &guard);
                state = target.publication;
                if (state == SESSION_UNSYNCED || state == SESSION_UNCERTAIN) state = session_confirm_profile(&target);
            }
            close(target.dir);
        }
    }
    if (guard.journal.lock >= 0) close(guard.journal.lock);
    return state;
}

/* Preserve the login PID and leave no child for the session to reap. For
 * ordinary clients EOF means exec; for the desktop EOF means cancellation. */
typedef struct { int reader, writer; } profile_exec_t;

static inline profile_exec_t profile_watch_client(const session_update_t *source, int reply, int desktop) {
    profile_exec_t none = {-1, -1};
    if (desktop) unsetenv(DESKTOP_READY_FD);
    if (!source->base.filesystem || session_system_only() || getuid() != geteuid() || getgid() != getegid()) return none;
    profile_last_good_t previous;
    session_settings_t settings;
    char text[256], record[320];
    if (session_parse_profile(strcpy(text, source->original), &settings) || !profile_good_read(source, &previous) ||
        (previous.version.filesystem && !session_difference(&previous.settings, &settings))) return none;
    int length = profile_good_encode(&settings, record);
    int channel[2];
    if (!length || (desktop ? socketpair(AF_UNIX, SOCK_STREAM, 0, channel) : pipe2(channel, O_CLOEXEC))) return none;
    pid_t launcher = getpid(), child = fork();
    if (!child) {
        close(channel[1]);
        if (reply >= 0) close(reply);
        if (fork() != 0) _exit(0);
        int confirmed;
        if (desktop) confirmed = desktop_wait_ready(channel[0], launcher, source);
        else {
            char failed;
            ssize_t n;
            do n = read(channel[0], &failed, 1); while (n < 0 && errno == EINTR);
            confirmed = !n;
        }
        close(channel[0]);
        if (confirmed && !kill(launcher, 0) && profile_good_save(source, &previous.version, record, length) != SESSION_DURABLE)
            fputs("Cannot confirm regional profile checkpoint.\n", stderr);
        _exit(0);
    }
    if (child < 0) {
        close(channel[0]);
        close(channel[1]);
        return none;
    }
    while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    if (desktop) {
        close(channel[0]);
        channel[0] = -1;
        char value[24];
        snprintf(value, sizeof(value), "%d", channel[1]);
        if (channel[1] <= 2 || setenv(DESKTOP_READY_FD, value, 1)) {
            close(channel[1]);
            return none;
        }
    }
    profile_exec_t watch = {channel[0], channel[1]};
    return watch;
}

static inline profile_exec_t profile_watch_exec(const session_update_t *source, int reply) {
    return profile_watch_client(source, reply, 0);
}

static inline void profile_exec_failed(profile_exec_t watch) {
    if (watch.writer < 0) return;
    int saved = errno;
    if (watch.reader >= 0) {
        /* Keep our own reader until cancellation to avoid SIGPIPE. */
        while (write(watch.writer, "!", 1) < 0 && errno == EINTR) {}
        close(watch.reader);
    } else unsetenv(DESKTOP_READY_FD);
    close(watch.writer);
    errno = saved;
}

#ifdef __cplusplus
}
#endif
#endif
