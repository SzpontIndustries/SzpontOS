#ifndef SZPONT_SETTINGS_RECOVERY_H
#define SZPONT_SETTINGS_RECOVERY_H

#include <SzpontSession/session_settings.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { SETTINGS_MAX = 4 * 1024 * 1024, SETTINGS_COUNT = 4 };
typedef struct {
    char active[256], committed[256], proof[256];
    int lock;
    file_version_t version;
} settings_journal_t;

typedef struct {
    struct stat st;
    file_version_t version;
    char *bytes;
} settings_snapshot_t;

static inline int settings_matches(const char *path, const file_version_t *expected) {
    file_version_t now;
    if (szpont_lversion(path, &now)) return !expected->filesystem && errno == ENOENT;
    return session_same_object(expected, &now) && expected->changes == now.changes;
}

/* A successful capture owns bytes (NULL for an absent file). */
static inline int settings_capture(const char *path, off_t limit, settings_snapshot_t *s) {
    memset(s, 0, sizeof(*s));
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT && settings_matches(path, &s->version);
    int ok = !fversion(fd, &s->version) && !fstat(fd, &s->st) && S_ISREG(s->st.st_mode) &&
             s->st.st_size >= 0 && s->st.st_size <= limit;
    if (ok) {
        s->bytes = (char *)malloc(s->st.st_size + 1);
        ok = s->bytes != NULL;
    }
    for (size_t pos = 0; ok && pos < (size_t)s->st.st_size;) {
        ssize_t n = read(fd, s->bytes + pos, s->st.st_size - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = 0; break; }
        pos += n;
    }
    if (!close(fd) && ok && settings_matches(path, &s->version)) return 1;
    free(s->bytes);
    s->bytes = NULL;
    return 0;
}

static inline int settings_parent(const char *path, char dir[256]) {
    const char *slash = strrchr(path, '/');
    if (!slash || slash - path >= 256) return 0;
    size_t n = slash == path ? 1 : (size_t)(slash - path);
    memcpy(dir, path, n);
    dir[n] = 0;
    return 1;
}

static inline int settings_sync(const char *path) {
    char dir[256];
    if (!settings_parent(path, dir)) return 0;
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    int ok = !fsync(fd);
    return !close(fd) && ok;
}

static inline int settings_replace(const char *path, const char *data, size_t size, mode_t mode,
                                   const file_version_t *expected, file_version_t *published) {
    char temp[256];
    if (!settings_parent(path, temp) || strlen(temp) + sizeof("/.settings-XXXXXX") > sizeof(temp)) return 0;
    strcat(temp, "/.settings-XXXXXX");
    int fd = mkstemp(temp);
    if (fd < 0) return 0;
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, data + done, size - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += n;
    }
    int ok = done == size && !fchmod(fd, mode) && !fsync(fd);
    file_version_t staged;
    int known = !fversion(fd, &staged);
    if (close(fd) || !known || !ok ||
        szpont_publish_file(temp, path, expected->filesystem ? 0 : RENAME_NOREPLACE,
                            &staged, expected->filesystem ? expected : NULL)) {
        if (known) szpont_publish_file(temp, NULL, 0, &staged, NULL);
        return 0;
    }
    *published = staged;
    return 1;
}

static inline int settings_restore(const char *path, const char *data, size_t size, mode_t mode,
                                   int existed, const file_version_t *published) {
    file_version_t restored;
    return (existed ? settings_replace(path, data, size, mode & 0777, published, &restored)
                    : !szpont_publish_file(path, NULL, 0, published, NULL)) && settings_sync(path);
}

static inline uint64_t settings_hash(const char *data, size_t size) {
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ (unsigned char)data[i]) * 1099511628211ULL;
    return hash;
}

/* SZPSET01 contains mount-local versions. Keep a separate durable witness
 * for each staged inode, bound to its exact journal record. Updating later
 * slots before extending the journal leaves every earlier prefix valid. */
typedef struct { uint64_t record, content, size, mode; } settings_witness_t;
typedef struct { settings_witness_t files[SETTINGS_COUNT]; uint64_t checksum; } settings_proof_t;

static inline int settings_remove(settings_journal_t *j, const char *name) {
    if (szpont_publish_file(name, NULL, 0, &j->version, NULL)) return 0;
    memset(&j->version, 0, sizeof(j->version));
    if (!settings_sync(name)) return 0;
    file_version_t v;
    if (!szpont_lversion(j->proof, &v)) szpont_publish_file(j->proof, NULL, 0, &v, NULL);
    return 1;
}

typedef struct {
    const char *path, *data;
    uint64_t index, size, mode, record;
    file_version_t base, published;
} settings_record_t;

/* Decode the entire log before touching any destination. Integers are
 * little endian on x86_64 and records need not be naturally aligned. */
static inline int settings_decode(const settings_snapshot_t *log, const char *const paths[4],
                                  settings_record_t files[4]) {
    const char *p = log->bytes;
    size_t left = log->st.st_size;
    uint64_t uid, checksum;
    if (left < 24 || memcmp(p, "SZPSET01", 8)) return 0;
    memcpy(&uid, p + 8, 8);
    memcpy(&checksum, p + left - 8, 8);
    if (uid != geteuid() || checksum != settings_hash(p, left - 8)) return 0;
    p += 16;
    left -= 24;
    unsigned count = 0, seen = 0;
    while (left) {
        uint64_t h[12];
        if (left < sizeof(h)) return 0;
        memcpy(h, p, sizeof(h));
        uint64_t i = h[0], len = h[1], size = h[2];
        if (i >= SETTINGS_COUNT || (seen & (1u << i)) || h[3] > 0777 || size > SETTINGS_MAX ||
            len >= 256 || len != strlen(paths[i]) || len + size > left - sizeof(h) ||
            memcmp(p + sizeof(h), paths[i], len) || !h[8] ||
            (!h[4] && (size || h[3] || h[5] || h[6] || h[7]))) return 0;
        seen |= 1u << i;
        settings_record_t *r = &files[count++];
        file_version_t base = {h[4], h[5], h[6], h[7]}, staged = {h[8], h[9], h[10], h[11]};
        if (session_same_object(&base, &staged)) return 0;
        r->base = base;
        r->published = staged;
        r->path = paths[i];
        r->index = i;
        r->data = p + sizeof(h) + len;
        r->size = size;
        r->mode = h[3];
        size_t total = sizeof(h) + len + size;
        r->record = settings_hash(p, total);
        p += total;
        left -= total;
    }
    return count;
}

static inline int settings_undo(const settings_record_t *r, const settings_witness_t *w, int *conflict) {
    settings_snapshot_t now;
    if (!settings_capture(r->path, SETTINGS_MAX, &now)) return 0;
    int exact = session_same_object(&now.version, &r->published) && now.version.changes == r->published.changes;
    int published = exact;
    if (w) {
        /* Ext2 recreates its generation and counter on mount. Never adopt a
         * replacement inode or an in-place edit solely because bytes match. */
        published = now.bytes && now.st.st_uid == geteuid() && now.version.inode == r->published.inode &&
                    (exact || !now.version.changes) &&
                    w->size == (uint64_t)now.st.st_size && w->mode == (now.st.st_mode & 0777) &&
                    w->content == settings_hash(now.bytes, w->size);
    }
    if (!published && (!!now.bytes != !!r->base.filesystem ||
        (now.bytes && ((uint64_t)now.st.st_size != r->size || (now.st.st_mode & 0777) != r->mode ||
                       memcmp(now.bytes, r->data, r->size))))) *conflict = 1;
    free(now.bytes);
    return published ? settings_restore(r->path, r->data, r->size, r->mode, !!r->base.filesystem, &now.version)
                     : settings_sync(r->path);
}

enum settings_result { SETTINGS_OK, SETTINGS_ROLLED_BACK, SETTINGS_CONFLICT, SETTINGS_BUSY,
                       SETTINGS_INVALID, SETTINGS_PENDING, SETTINGS_IO };

static inline enum settings_result settings_replay(settings_journal_t *j, const settings_snapshot_t *log,
                                                   int committed, const char *const paths[4]) {
    settings_record_t files[4];
    int count = settings_decode(log, paths, files);
    if (!count) return SETTINGS_INVALID;
    j->version = log->version;
    if (committed) return settings_sync(j->committed) && settings_remove(j, j->committed) ? SETTINGS_OK : SETTINGS_IO;
    settings_snapshot_t side;
    settings_proof_t proof;
    if (!settings_capture(j->proof, sizeof(proof), &side)) return SETTINGS_INVALID;
    int witnessed = side.bytes != NULL;
    if (witnessed) {
        if (side.st.st_size == sizeof(proof)) memcpy(&proof, side.bytes, sizeof(proof));
        free(side.bytes);
        if (side.st.st_size != sizeof(proof) || side.st.st_uid != geteuid() ||
            proof.checksum != settings_hash((const char *)proof.files, sizeof(proof.files))) return SETTINGS_INVALID;
        for (int i = 0; i < count; ++i)
            if (proof.files[files[i].index].record != files[i].record) return SETTINGS_INVALID;
    }
    int conflict = 0;
    while (count) {
        const settings_record_t *r = &files[--count];
        if (!settings_undo(r, witnessed ? &proof.files[r->index] : NULL, &conflict)) return SETTINGS_IO;
    }
    if (!settings_remove(j, j->active)) return SETTINGS_IO;
    return conflict ? SETTINGS_CONFLICT : SETTINGS_ROLLED_BACK;
}

/* The lock inode is permanent. The caller releases it after the first read,
 * including on error. Only a writer may create the profile directories. */
static inline enum settings_result settings_begin(settings_journal_t *j, const char *dir,
                                                  const char *const paths[4], int startup) {
    char lock[256];
    struct stat st;
    if (strlen(dir) + sizeof("/.settings.committed") > sizeof(lock)) return SETTINGS_IO;
    strcat(strcpy(j->active, dir), "/.settings.journal");
    strcat(strcpy(j->committed, dir), "/.settings.committed");
    strcat(strcpy(j->proof, dir), "/.settings.proof");
    strcat(strcpy(lock, dir), "/.settings.lock");
    j->lock = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
    if (j->lock < 0 || fstat(j->lock, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid()) return SETTINGS_IO;
    if (flock(j->lock, LOCK_EX | LOCK_NB)) return SETTINGS_BUSY;
    settings_snapshot_t pending, done;
    const off_t limit = 4 * SETTINGS_MAX + 4096;
    if (!settings_capture(j->active, limit, &pending)) return SETTINGS_INVALID;
    enum settings_result result = SETTINGS_INVALID;
    if (settings_capture(j->committed, limit, &done)) {
        if (!pending.bytes && !done.bytes) result = SETTINGS_OK;
        else if (!pending.bytes || !done.bytes) {
            const settings_snapshot_t *log = pending.bytes ? &pending : &done;
            if (log->st.st_uid == geteuid() && !(log->st.st_mode & 0022))
                result = startup ? settings_replay(j, log, !!done.bytes, paths) : SETTINGS_PENDING;
        }
        free(done.bytes);
    }
    free(pending.bytes);
    return result;
}

static inline int settings_login(const char *home, int graphical) {
    char dir[256], appearance[256], terminal[256], session[256], mime[256];
    if (getuid() != geteuid() || getgid() != getegid()) { errno = EACCES; return -1; }
    if (session_profile_path(home, dir, 0)) {
        if (errno == ENOENT || !graphical) return load_system_session_settings();
        return -1;
    }
    strcat(strcpy(appearance, dir), "/appearance.conf");
    strcat(strcpy(terminal, dir), "/terminal.conf");
    strcat(strcpy(session, dir), "/session.conf");
    strcat(strcpy(mime, home), "/.config/szpontos-mimeapps.list");
    const char *paths[] = {appearance, terminal, session, mime};
    settings_journal_t j;
    memset(&j, 0, sizeof(j));
    j.lock = -1;
    enum settings_result result = settings_begin(&j, dir, paths, 1);
    int rc;
    if (result <= SETTINGS_CONFLICT) rc = load_account_session_settings(home);
    else {
        /* A desktop would read appearance and XDG independently. Keep the
         * console available for repairs without importing a torn region. */
        rc = graphical ? -1 : load_system_session_settings();
        if (graphical) errno = result == SETTINGS_BUSY ? EBUSY : EIO;
    }
    int error = errno;
    if (j.lock >= 0) close(j.lock);
    errno = error;
    return rc;
}

#ifdef __cplusplus
}
#endif
#endif
