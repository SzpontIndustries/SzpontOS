#ifndef SZPONT_SETTINGS_RECOVERY_H
#define SZPONT_SETTINGS_RECOVERY_H

#include <SzpontSession/session_settings.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { SETTINGS_MAX = 4 * 1024 * 1024, SETTINGS_LEGACY_COUNT = 4,
       SETTINGS_DIRS = 4, SETTINGS_XDG = 5, SETTINGS_V3_COUNT = 6,
       SETTINGS_DESKTOP = 6, SETTINGS_V4_COUNT = 7, SETTINGS_VIEWER = 7, SETTINGS_V5_COUNT = 8,
       SETTINGS_CLIPBOARD = 8, SETTINGS_V6_COUNT = 9, SETTINGS_SEARCHES = 9,
       SETTINGS_SCOPE = 10, SETTINGS_V7_COUNT = 11, SETTINGS_SZPONTER_SEARCHES = 11,
       SETTINGS_TERMINAL_SEARCHES = 12, SETTINGS_COUNT = 13,
       SETTINGS_STARTUP_MAX = 64, SETTINGS_RECORDS = SETTINGS_COUNT + SETTINGS_STARTUP_MAX,
       SETTINGS_LOG_MAX = SETTINGS_COUNT * SETTINGS_MAX + 4096 + 2 * SETTINGS_MAX,
       SETTINGS_PATH_MAX = 512 };

static inline int settings_sync(const char *path);
enum settings_root_mode { SETTINGS_EXISTING, SETTINGS_CREATE, SETTINGS_OPTIONAL };

/* Only private, account-relative configuration trees can be selected again
 * after login clears the environment. Check every component without links. */
static inline int settings_config_root(const char *home, const char *root, enum settings_root_mode mode) {
    char path[256];
    size_t n = strlen(home);
    if (n == 1 && *root == '/' && root[1] != '/') n = 0;
    if (strncmp(home, root, n) || root[n] != '/' || strlen(root) > 220 || strpbrk(root, "\r\n")) return 0;
    strcpy(path, root);
    int absent = 0;
    for (char *part = path + n + 1; ; ) {
        char *end = strchr(part, '/');
        if (end) *end = 0;
        if (!*part || !strcmp(part, ".") || !strcmp(part, "..")) return 0;
        struct stat st;
        if (!absent && lstat(path, &st)) {
            if (errno != ENOENT || mode == SETTINGS_EXISTING) return 0;
            if (mode == SETTINGS_OPTIONAL) absent = 1;
            else if (mkdir(path, 0700) || !settings_sync(path) || lstat(path, &st)) return 0;
        }
        if (!absent && (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022))) return 0;
        if (!end) return 1;
        *end = '/';
        part = end + 1;
    }
}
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

static inline int settings_sync_directory(const char *dir) {
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    int ok = !fsync(fd);
    return !close(fd) && ok;
}

static inline int settings_sync(const char *path) {
    char dir[256];
    return settings_parent(path, dir) && settings_sync_directory(dir);
}

typedef int (*settings_before_publish_t)(void *, const file_version_t *);
static inline int settings_replace_in(const char *path, const char *data, size_t size, mode_t mode,
                                   const file_version_t *expected, file_version_t *published,
                                   settings_before_publish_t before, void *context, const file_version_t *directory) {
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
    if (close(fd) || !known || !ok || (before && !before(context, &staged))) ok = 0;
    const file_version_t *old = expected->filesystem ? expected : NULL;
    if (ok && directory) {
        char dir[256];
        file_version_t parent;
        unsigned long epoch = szpont_tree_epoch();
        ok = settings_parent(path, dir) && !szpont_lversion(dir, &parent) && session_same_object(directory, &parent) &&
             !szpont_publish_sibling(temp, path, &staged, old, &parent, epoch);
    } else if (ok) ok = !szpont_publish_file(temp, path, old ? 0 : RENAME_NOREPLACE, &staged, old);
    if (!ok) {
        if (known) szpont_publish_file(temp, NULL, 0, &staged, NULL);
        return 0;
    }
    *published = staged;
    return 1;
}

static inline int settings_replace_checked(const char *path, const char *data, size_t size, mode_t mode,
                                   const file_version_t *expected, file_version_t *published,
                                   settings_before_publish_t before, void *context) {
    return settings_replace_in(path, data, size, mode, expected, published, before, context, NULL);
}

static inline int settings_replace(const char *path, const char *data, size_t size, mode_t mode,
                                   const file_version_t *expected, file_version_t *published) {
    return settings_replace_checked(path, data, size, mode, expected, published, NULL, NULL);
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

/* Both formats contain mount-local versions. Keep a separate durable witness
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
    file_version_t parent;
    settings_witness_t witness;
    char sibling[256];
} settings_record_t;

/* Only direct .desktop children, the schedule and the publisher's private temporary names.
 * The root must also agree with any fixed XDG records in the same log. */
static inline int settings_startup_path(const char *home, const char *path, const char *leaf, char root[256]) {
    char dir[256];
    if (!settings_parent(path, dir)) return 0;
    const char *name = strrchr(path, '/') + 1;
    size_t n = strlen(name);
    if (n <= 8 || n > 255 || (strcmp(name + n - 8, ".desktop") && strcmp(name, ".szpont-schedule")) ||
        strpbrk(name, "\r\n") ||
        strlen(leaf) != 11 || strncmp(leaf, ".xdg-", 5) || strspn(leaf + 5,
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != 6) return 0;
    char *suffix = strrchr(dir, '/');
    if (!suffix || strcmp(suffix, "/autostart")) return 0;
    *suffix = 0;
    if ((*root && strcmp(root, dir)) || strlen(dir) > 220) return 0;
    strcpy(root, dir);
    *suffix = '/';
    struct stat st;
    return settings_config_root(home, root, SETTINGS_EXISTING) && !lstat(dir, &st) &&
           S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 0022) ? 1 : -1;
}

static const char *const settings_suffix[SETTINGS_V4_COUNT] = {
    "/szpontos/appearance.conf", "/szpontos/terminal.conf", "/session.conf",
    "/szpontos-mimeapps.list", "/user-dirs.dirs", "/.settings.xdg", "/szpontdesktop.conf"
};

static inline const char *settings_profile_suffix(unsigned index, char private_name[64]) {
    if (index < SETTINGS_V4_COUNT) return settings_suffix[index];
    if (index == SETTINGS_SZPONTER_SEARCHES) return "/szpontos/szponter-searches.conf";
    if (index == SETTINGS_TERMINAL_SEARCHES) return "/szpontos/terminal-searches.conf";
    snprintf(private_name, 64, "/szpontos/%s-%u.conf",
             index == SETTINGS_VIEWER ? "szpontview-defaults" : index == SETTINGS_CLIPBOARD ? "clipboard-pins" :
             index == SETTINGS_SEARCHES ? "launcher-searches" : "launcher-scope", (unsigned)geteuid());
    return private_name;
}

static inline unsigned settings_slots(const char *magic) {
    if (!memcmp(magic, "SZPSET01", 8)) return SETTINGS_LEGACY_COUNT;
    if (!memcmp(magic, "SZPSET04", 8)) return SETTINGS_V4_COUNT;
    if (!memcmp(magic, "SZPSET05", 8)) return SETTINGS_V5_COUNT;
    if (!memcmp(magic, "SZPSET06", 8)) return SETTINGS_V6_COUNT;
    if (!memcmp(magic, "SZPSET07", 8)) return SETTINGS_V7_COUNT;
    if (!memcmp(magic, "SZPSET08", 8)) return SETTINGS_COUNT;
    return SETTINGS_V3_COUNT;
}

/* Decode the entire log before touching any destination. Return the record
 * count, zero for corruption, -1 for inaccessible paths or -2 for a foreign UID.
 * Integers are little endian and records need not be naturally aligned. */
static inline int settings_decode(const settings_snapshot_t *log, const char *home, const char *dir,
                                  settings_record_t files[SETTINGS_RECORDS], char paths[SETTINGS_RECORDS][SETTINGS_PATH_MAX]) {
    const char *p = log->bytes;
    size_t left = log->st.st_size;
    uint64_t uid, checksum;
    if (left < 24) return 0;
    int legacy = !memcmp(p, "SZPSET01", 8);
    unsigned slots = settings_slots(p);
    int extended = slots >= SETTINGS_V4_COUNT || !memcmp(p, "SZPSET03", 8);
    if (!legacy && !extended && memcmp(p, "SZPSET02", 8)) return 0;
    char root[256] = {0};
    memcpy(&uid, p + 8, 8);
    memcpy(&checksum, p + left - 8, 8);
    if (checksum != settings_hash(p, left - 8)) return 0;
    if (uid != geteuid()) return -2;
    p += 16;
    left -= 24;
    unsigned count = 0, seen = 0, next = SETTINGS_COUNT;
    while (left) {
        uint64_t h[12];
        if (left < sizeof(h)) return 0;
        memcpy(h, p, sizeof(h));
        uint64_t i = h[0], len = h[1], size = h[2];
        if (extended && i >= slots) {
            /* Map earlier startup indices past all current fixed slots. */
            if (i - slots != next - SETTINGS_COUNT) return 0;
            i = next;
            /* v3: common header, parent token, result hash/size/mode, sibling
             * basename (11 bytes), target path and unmodified preimage. */
            uint64_t x[7];
            size_t header = sizeof(h) + sizeof(x) + 11;
            if (next >= SETTINGS_RECORDS || left < header || len >= SETTINGS_PATH_MAX ||
                size > SETTINGS_MAX || len + size > left - header || h[3] > 0777 ||
                (!h[4] && (size || h[3] || h[5] || h[6] || h[7]))) return 0;
            memcpy(x, p + sizeof(h), sizeof(x));
            if (!x[0] || (h[4] && h[4] != x[0]) || (h[8] && h[8] != x[0]) ||
                x[5] > SETTINGS_MAX || x[6] > 0777 ||
                (!h[8] && (!h[4] || h[9] || h[10] || h[11] || x[4] || x[5] || x[6]))) return 0;
            char leaf[12];
            memcpy(leaf, p + header - 11, 11);
            leaf[11] = 0;
            memcpy(paths[i], p + header, len);
            paths[i][len] = 0;
            if (strlen(paths[i]) != len) return 0;
            int valid = settings_startup_path(home, paths[i], leaf, root);
            if (valid != 1) return valid;
            settings_record_t *r = &files[count];
            strcat(strcat(strcpy(r->sibling, root), "/autostart/"), leaf);
            for (unsigned j = 0; j < count; ++j)
                if (!strcmp(paths[i], files[j].path) || (files[j].index >= SETTINGS_COUNT &&
                    !strcmp(r->sibling, files[j].sibling))) return 0;
            file_version_t base = {h[4], h[5], h[6], h[7]}, staged = {h[8], h[9], h[10], h[11]};
            file_version_t parent = {x[0], x[1], x[2], x[3]};
            if (session_same_object(&base, &staged) || session_same_object(&parent, &base) ||
                session_same_object(&parent, &staged)) return 0;
            r->index = next++;
            r->base = base;
            r->published = staged;
            r->parent = parent;
            r->witness.content = x[4];
            r->witness.size = x[5];
            r->witness.mode = x[6];
            r->path = paths[i];
            r->data = p + header + len;
            r->size = size;
            r->mode = h[3];
            ++count;
            p += header + len + size;
            left -= header + len + size;
            continue;
        }
        if (i >= slots || (seen & (1u << i)) || h[3] > 0777 || (i >= SETTINGS_CLIPBOARD && (h[3] & 0077)) || size > SETTINGS_MAX ||
            len >= 256 || len + size > left - sizeof(h) || !h[8] ||
            (!h[4] && (size || h[3] || h[5] || h[6] || h[7]))) return 0;
        char viewer[64];
        const char *suffix = settings_profile_suffix(i, viewer);
        size_t tail = strlen(suffix);
        const char *name = p + sizeof(h);
        if (len <= tail || memchr(name, 0, len) || memcmp(name + len - tail, suffix, tail)) return 0;
        memcpy(paths[i], name, len);
        paths[i][len - tail] = 0;
        if (i == 2 || i == SETTINGS_XDG) {
            if (strcmp(paths[i], dir)) return 0;
        } else {
            if (*root && strcmp(root, paths[i])) return 0;
            strcpy(root, paths[i]);
            if (!settings_config_root(home, root, SETTINGS_EXISTING)) return -1;
            if (i < 2 || i >= SETTINGS_VIEWER) {
                char ui[256];
                if (!settings_config_root(home, strcat(strcpy(ui, root), "/szpontos"), SETTINGS_EXISTING)) return -1;
            }
        }
        strcpy(paths[i] + len - tail, suffix);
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

enum settings_result { SETTINGS_OK, SETTINGS_ROLLED_BACK, SETTINGS_CONFLICT, SETTINGS_BUSY,
                       SETTINGS_INVALID, SETTINGS_PENDING, SETTINGS_IO, SETTINGS_OWNER,
                       SETTINGS_ACTIVE, SETTINGS_COMMITTED, SETTINGS_QUARANTINED,
                       SETTINGS_BAD_PROFILE };
enum settings_file_state { SETTINGS_UNKNOWN, SETTINGS_BASE, SETTINGS_PUBLISHED, SETTINGS_CHANGED,
                           SETTINGS_PRESENT, SETTINGS_ABSENT, SETTINGS_UNREADABLE, SETTINGS_FOREIGN };

/* SZPREP05 wraps the complete original log, including its checksum. Entries
 * follow log order (not slot order). All fields are little-endian u64s. */
typedef struct {
    uint64_t restore, content, size, mode;
    file_version_t target, parent;
} settings_decision_t;
typedef struct {
    char magic[8];
    uint64_t count;
    settings_decision_t items[SETTINGS_RECORDS];
} settings_repair_t;

static inline size_t settings_repair_size(const char *magic) {
    unsigned slots = !memcmp(magic, "SZPREP01", 8) ? SETTINGS_V4_COUNT :
                     !memcmp(magic, "SZPREP02", 8) ? SETTINGS_V5_COUNT :
                     !memcmp(magic, "SZPREP03", 8) ? SETTINGS_V6_COUNT :
                     !memcmp(magic, "SZPREP04", 8) ? SETTINGS_V7_COUNT : SETTINGS_COUNT;
    return sizeof(settings_repair_t) - (SETTINGS_COUNT - slots) * sizeof(settings_decision_t);
}

/* Records borrow their payloads from log. Inspection never publishes or removes
 * anything; keep the profile lock until the plan has been consumed. */
typedef struct {
    settings_snapshot_t log;
    file_version_t artifacts[3]; /* active, committed, proof */
    settings_record_t files[SETTINGS_RECORDS];
    file_version_t versions[SETTINGS_RECORDS];
    enum settings_file_state states[SETTINGS_RECORDS];
    char paths[SETTINGS_RECORDS][SETTINGS_PATH_MAX];
    settings_proof_t proof;
    settings_repair_t repair;
    settings_decision_t observed[SETTINGS_RECORDS];
    file_version_t siblings[SETTINGS_RECORDS];
    file_version_t directory, lock_version;
    char home[201];
    int count, witnessed, repairing;
} settings_plan_t;

static inline enum settings_file_state settings_probe(const settings_record_t *r, const settings_witness_t *w,
                                                      file_version_t *version) {
    settings_snapshot_t now;
    if (!settings_capture(r->path, SETTINGS_MAX, &now)) return SETTINGS_UNREADABLE;
    *version = now.version;
    if (now.bytes && (now.st.st_uid != geteuid() || (now.st.st_mode & 07022) || now.st.st_nlink != 1 ||
                      (r->index >= SETTINGS_CLIPBOARD && r->index < SETTINGS_COUNT && (now.st.st_mode & 0077)))) {
        free(now.bytes);
        return SETTINGS_FOREIGN;
    }
    int exact = session_same_object(&now.version, &r->published) && now.version.changes == r->published.changes;
    int published = exact;
    if (w) {
        /* Ext2 recreates its generation and counter on mount. Never adopt a
         * replacement inode or an in-place edit solely because bytes match. */
        published = now.bytes && now.st.st_uid == geteuid() && now.version.inode == r->published.inode &&
                    (exact || (r->index < SETTINGS_COUNT && !now.version.changes)) &&
                    w->size == (uint64_t)now.st.st_size && w->mode == (now.st.st_mode & 0777) &&
                    w->content == settings_hash(now.bytes, w->size);
    }
    int base = !!now.bytes == !!r->base.filesystem &&
        (!now.bytes || ((uint64_t)now.st.st_size == r->size && (now.st.st_mode & 0777) == r->mode &&
                        !memcmp(now.bytes, r->data, r->size)));
    free(now.bytes);
    return published ? SETTINGS_PUBLISHED : base ? SETTINGS_BASE : SETTINGS_CHANGED;
}

static inline int settings_parked_mask(const settings_record_t *r) {
    settings_snapshot_t s;
    if (!settings_capture(r->sibling, SETTINGS_MAX, &s)) return 0;
    int ok = s.bytes && session_same_version(&s.version, &r->base) && s.st.st_uid == geteuid() &&
             (s.st.st_mode & 0777) == r->mode && (uint64_t)s.st.st_size == r->size && !memcmp(s.bytes, r->data, r->size);
    free(s.bytes);
    return ok;
}

/* A parked mask proves removal; absence alone is never proof. A staged
 * replacement may still be beside the original after an interrupted save. */
static inline enum settings_file_state settings_startup_probe(const settings_record_t *r, file_version_t *version) {
    char dir[256];
    file_version_t parent, sibling;
    if (!settings_parent(r->path, dir) || szpont_lversion(dir, &parent) ||
        !session_same_object(&parent, &r->parent)) return SETTINGS_CHANGED;
    if (session_probe_name(r->sibling, &sibling)) return SETTINGS_UNREADABLE;
    enum settings_file_state state = settings_probe(r, &r->witness, version);
    if (state == SETTINGS_FOREIGN || state == SETTINGS_UNREADABLE) return state;
    if (!r->published.filesystem) {
        if (!version->filesystem && session_same_version(&sibling, &r->base)) {
            if (!settings_parked_mask(r)) return SETTINGS_UNREADABLE;
            state = SETTINGS_PUBLISHED;
        }
        else if (sibling.filesystem || !session_same_version(version, &r->base)) state = SETTINGS_CHANGED;
    } else if (sibling.filesystem && (state != SETTINGS_BASE || !session_same_version(&sibling, &r->published))) {
        state = SETTINGS_CHANGED;
    }
    if (!settings_matches(dir, &parent) || !settings_matches(r->path, version) ||
        !settings_matches(r->sibling, &sibling)) return SETTINGS_UNREADABLE;
    return state;
}

static inline int settings_startup_finish(const settings_record_t *r, int committed) {
    if (committed && r->published.filesystem) return 1;
    char dir[256];
    if (!settings_parent(r->path, dir)) return 0;
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    file_version_t parent, target, sibling, restored;
    int ok = !flock(fd, LOCK_EX | LOCK_NB);
    unsigned long epoch = szpont_tree_epoch();
    ok = ok && !fversion(fd, &parent) && session_same_object(&parent, &r->parent) &&
         settings_matches(dir, &parent) && !session_probe_name(r->sibling, &sibling);
    if (ok && committed) {
        /* A crash after cleanup but before retiring the commit is harmless. */
        ok = !sibling.filesystem || (session_same_version(&sibling, &r->base) && settings_parked_mask(r) &&
             !szpont_publish_sibling(r->sibling, NULL, &r->base, NULL, &parent, epoch));
    } else if (ok) {
        enum settings_file_state state = settings_startup_probe(r, &target);
        if (state == SETTINGS_BASE) {
            ok = !sibling.filesystem || !szpont_publish_sibling(r->sibling, NULL, &r->published, NULL, &parent, epoch);
        } else if (state != SETTINGS_PUBLISHED) ok = 0;
        else if (!r->published.filesystem)
            ok = !szpont_publish_sibling(r->sibling, r->path, &r->base, NULL, &parent, epoch);
        else if (!r->base.filesystem)
            ok = !szpont_publish_sibling(r->path, NULL, &target, NULL, &parent, epoch);
        else ok = settings_replace_in(r->path, r->data, r->size, r->mode, &target, &restored, NULL, NULL, &parent);
    }
    ok = ok && !fsync(fd) && !szpont_lversion(dir, &parent) && session_same_object(&parent, &r->parent);
    return !close(fd) && ok;
}

static inline const char *settings_artifact(const settings_journal_t *j, int i) {
    return i == 0 ? j->active : i == 1 ? j->committed : j->proof;
}

static inline int settings_unchanged(const settings_journal_t *j, const settings_plan_t *p) {
    char dir[256], lock[256];
    file_version_t parent, held;
    if (getuid() != geteuid() || getgid() != getegid() || session_profile_path(p->home, dir, 0) ||
        szpont_lversion(dir, &parent) || !session_same_object(&parent, &p->directory) ||
        fversion(j->lock, &held) || !session_same_version(&held, &p->lock_version) ||
        !settings_matches(strcat(strcpy(lock, dir), "/.settings.lock"), &held)) return 0;
    for (int i = 0; i < 3; ++i)
        if (!settings_matches(settings_artifact(j, i), &p->artifacts[i])) return 0;
    return 1;
}

static inline int settings_observe(settings_plan_t *p, int i) {
    const settings_record_t *r = &p->files[i];
    settings_decision_t *d = &p->observed[i];
    char dir[256];
    if (!settings_parent(r->path, dir) || szpont_lversion(dir, &d->parent)) return 0;
    if (r->index >= SETTINGS_COUNT) {
        if (!session_same_object(&r->parent, &d->parent) || session_probe_name(r->sibling, &p->siblings[i])) return 0;
        if (p->siblings[i].filesystem) {
            const file_version_t *expected = r->published.filesystem ? &r->published : &r->base;
            struct stat st;
            if (!session_same_version(expected, &p->siblings[i]) || lstat(r->sibling, &st) ||
                !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 07022) ||
                (!r->published.filesystem && !settings_parked_mask(r))) return 0;
        }
    }
    settings_snapshot_t s;
    if (!settings_capture(r->path, SETTINGS_MAX, &s)) return 0;
    d->target = s.version;
    if (s.bytes) {
        d->size = s.st.st_size;
        d->mode = s.st.st_mode & 0777;
        d->content = settings_hash(s.bytes, d->size);
        free(s.bytes);
    }
    return session_same_version(&p->versions[r->index], &d->target) && settings_matches(dir, &d->parent);
}

static inline enum settings_result settings_inspect(settings_journal_t *j, const char *dir,
                                                     const char *home, settings_plan_t *p) {
    const off_t limit = SETTINGS_LOG_MAX + sizeof(settings_repair_t) + 8;
    int oversized = 0;
    for (int i = 0; i < 3; ++i) {
        const char *name = settings_artifact(j, i);
        struct stat st;
        if (szpont_lversion(name, &p->artifacts[i])) {
            if (errno != ENOENT) return SETTINGS_IO;
            continue;
        }
        if (lstat(name, &st)) return SETTINGS_IO;
        if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 07022) || st.st_nlink != 1) return SETTINGS_OWNER;
        if (i < 2 && st.st_size > limit) oversized = 1;
        if (i == 2 && st.st_size > (off_t)sizeof(p->proof) && p->artifacts[0].filesystem) oversized = 1;
    }
    int active = !!p->artifacts[0].filesystem, committed = !!p->artifacts[1].filesystem;
    if (!active && !committed) return SETTINGS_OK;
    if (oversized || (active && committed)) return SETTINGS_INVALID;
    if (!settings_capture(settings_artifact(j, committed), limit, &p->log) || !p->log.bytes ||
        !settings_unchanged(j, p)) return SETTINGS_IO;
    settings_snapshot_t inner = p->log, *log = &inner;
    if (log->st.st_size >= 8 && (!memcmp(log->bytes, "SZPREP01", 8) || !memcmp(log->bytes, "SZPREP02", 8) ||
                                !memcmp(log->bytes, "SZPREP03", 8) || !memcmp(log->bytes, "SZPREP04", 8) ||
                                !memcmp(log->bytes, "SZPREP05", 8))) {
        size_t prefix = settings_repair_size(log->bytes);
        if (committed || log->st.st_size < (off_t)prefix + 8) return SETTINGS_INVALID;
        uint64_t checksum;
        memcpy(&checksum, log->bytes + log->st.st_size - 8, 8);
        if (checksum != settings_hash(log->bytes, log->st.st_size - 8)) return SETTINGS_INVALID;
        memcpy(&p->repair, log->bytes, prefix);
        if (p->repair.count > (prefix - offsetof(settings_repair_t, items)) / sizeof(settings_decision_t))
            return SETTINGS_INVALID;
        log->bytes += prefix;
        log->st.st_size -= prefix + 8;
        p->repairing = 1;
    }
    if (log->st.st_size > SETTINGS_LOG_MAX) return SETTINGS_INVALID;
    int count = settings_decode(log, home, dir, p->files, p->paths);
    if (count == -2) return SETTINGS_OWNER;
    if (count < 0) return SETTINGS_IO;
    if (!count) return SETTINGS_INVALID;
    if (p->repairing && p->repair.count != (uint64_t)count) return SETTINGS_INVALID;
    if (committed) { p->count = count; return SETTINGS_COMMITTED; }
    settings_snapshot_t side;
    memset(&side, 0, sizeof(side));
    /* A v3 autostart-only prefix carries its own witnesses. An orphan proof
     * may belong to a previous transaction or the next, unfinished record. */
    int fixed = 0;
    for (int i = 0; i < count; ++i) fixed |= p->files[i].index < SETTINGS_COUNT;
    if (fixed && !settings_capture(j->proof, sizeof(p->proof), &side)) return SETTINGS_IO;
    p->witnessed = side.bytes != NULL;
    if (fixed && !p->witnessed && memcmp(log->bytes, "SZPSET01", 8)) return SETTINGS_INVALID;
    if (p->witnessed) {
        size_t slots = settings_slots(log->bytes);
        size_t bytes = slots * sizeof(settings_witness_t);
        int valid = side.st.st_size == (off_t)(bytes + sizeof(p->proof.checksum)) && side.st.st_uid == geteuid();
        if (valid) {
            memcpy(p->proof.files, side.bytes, bytes);
            memcpy(&p->proof.checksum, side.bytes + bytes, sizeof(p->proof.checksum));
            valid = p->proof.checksum == settings_hash(side.bytes, bytes);
        }
        free(side.bytes);
        if (!valid || !settings_unchanged(j, p)) return SETTINGS_INVALID;
        for (int i = 0; i < count; ++i)
            if (p->files[i].index < SETTINGS_COUNT &&
                p->proof.files[p->files[i].index].record != p->files[i].record) return SETTINGS_INVALID;
    }
    p->count = count;
    for (int i = 0; i < count; ++i) {
        const settings_record_t *r = &p->files[i];
        unsigned k = r->index;
        if (r->mode & 0022) return SETTINGS_OWNER;
        if (p->repairing) {
            const settings_decision_t *d = &p->repair.items[i];
            if (d->restore > 1 || !d->parent.filesystem || d->size > SETTINGS_MAX || d->mode > 0777 ||
                (d->mode & 0022) || (!d->target.filesystem && (d->size || d->content || d->mode ||
                 d->target.inode || d->target.generation || d->target.changes))) return SETTINGS_INVALID;
        }
        p->states[k] = k >= SETTINGS_COUNT ? settings_startup_probe(r, &p->versions[k]) :
                       settings_probe(r, p->witnessed ? &p->proof.files[k] : NULL, &p->versions[k]);
        if (p->states[k] == SETTINGS_FOREIGN) return SETTINGS_OWNER;
        if (p->states[k] == SETTINGS_UNREADABLE) return SETTINGS_IO;
        if (!settings_observe(p, i)) return SETTINGS_IO;
    }
    return SETTINGS_ACTIVE;
}

static inline int settings_needs_review(const settings_plan_t *p) {
    for (int i = 0; i < p->count; ++i) {
        unsigned k = p->files[i].index;
        if (!p->repairing) {
            if (p->states[k] == SETTINGS_CHANGED) return 1;
            continue;
        }
        const settings_decision_t *d = &p->repair.items[i], *now = &p->observed[i];
        if (!session_same_object(&d->parent, &now->parent)) return 1;
        if (!d->restore || p->states[k] == SETTINGS_BASE) continue;
        if (!session_same_version(&d->target, &now->target) || d->size != now->size ||
            d->mode != now->mode || d->content != now->content) return 1;
    }
    return 0;
}

static inline int settings_guard_target(const settings_plan_t *p, int i, file_version_t *parent) {
    const settings_record_t *r = &p->files[i];
    char dir[256];
    struct stat st;
    if (!settings_parent(r->path, dir)) return 0;
    if (r->index >= SETTINGS_COUNT) {
        char root[256] = {0};
        if (settings_startup_path(p->home, r->path, strrchr(r->sibling, '/') + 1, root) != 1) return 0;
    } else if (!settings_config_root(p->home, dir, SETTINGS_EXISTING)) return 0;
    if (szpont_lversion(dir, parent) || !session_same_object(parent, &p->observed[i].parent) ||
        !settings_matches(r->path, &p->versions[r->index])) return 0;
    return !p->versions[r->index].filesystem || (!lstat(r->path, &st) && S_ISREG(st.st_mode) &&
           st.st_uid == geteuid() && !(st.st_mode & 07022) && st.st_nlink == 1 &&
           (r->index < SETTINGS_CLIPBOARD || r->index >= SETTINGS_COUNT || !(st.st_mode & 0077)));
}

typedef struct {
    settings_journal_t *journal;
    const settings_plan_t *plan;
    int index;
} settings_publish_guard_t;

static inline int settings_restore_valid(void *arg, const file_version_t *staged) {
    (void)staged;
    settings_publish_guard_t *guard = (settings_publish_guard_t *)arg;
    file_version_t parent;
    return settings_guard_target(guard->plan, guard->index, &parent) &&
           settings_unchanged(guard->journal, guard->plan);
}

/* A kept target is never renamed, even if it still matches the staged inode.
 * An interrupted restore is complete once its preimage is visible. */
static inline int settings_apply_decision(settings_journal_t *j, const settings_plan_t *p, int i) {
    const settings_record_t *r = &p->files[i];
    unsigned k = r->index;
    char dir[256];
    if (!settings_parent(r->path, dir)) return 0;
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    file_version_t parent, held, restored;
    unsigned long epoch = szpont_tree_epoch();
    int ok = (k < SETTINGS_COUNT || !flock(fd, LOCK_EX | LOCK_NB)) && !fversion(fd, &held) &&
             settings_unchanged(j, p) && settings_guard_target(p, i, &parent) && session_same_version(&held, &parent);
    const file_version_t *target = &p->versions[k];
    int cleanup = k >= SETTINGS_COUNT && p->siblings[i].filesystem;
    if (ok && (!p->repairing || p->repair.items[i].restore) && p->states[k] != SETTINGS_BASE) {
        settings_publish_guard_t guard = {j, p, i};
        if (cleanup && !r->published.filesystem) {
            ok = !szpont_publish_sibling(r->sibling, r->path, &p->siblings[i],
                                         target->filesystem ? target : NULL, &parent, epoch);
            cleanup = 0;
        } else if (r->base.filesystem)
            ok = settings_replace_in(r->path, r->data, r->size, r->mode, target, &restored,
                                     settings_restore_valid, &guard, &parent);
        else if (target->filesystem) ok = !szpont_publish_sibling(r->path, NULL, target, NULL, &parent, epoch);
    }
    if (ok && cleanup) {
        epoch = szpont_tree_epoch();
        ok = !fversion(fd, &held) && session_same_object(&held, &parent) && settings_unchanged(j, p) &&
             !szpont_publish_sibling(r->sibling, NULL, &p->siblings[i], NULL, &held, epoch);
    }
    ok = ok && !fsync(fd);
    return !close(fd) && ok;
}

static inline enum settings_result settings_replay(settings_journal_t *j, const settings_plan_t *p,
                                                   enum settings_result state) {
    if (state != SETTINGS_ACTIVE && state != SETTINGS_COMMITTED) return state;
    if (!settings_unchanged(j, p)) return SETTINGS_IO;
    j->version = p->log.version;
    if (state == SETTINGS_COMMITTED) {
        if (!settings_sync(j->committed)) return SETTINGS_IO;
        for (int i = 0; i < p->count; ++i)
            if (p->files[i].index >= SETTINGS_COUNT && !settings_startup_finish(&p->files[i], 1)) return SETTINGS_IO;
        return settings_remove(j, j->committed) ? SETTINGS_OK : SETTINGS_IO;
    }
    if (settings_needs_review(p)) return SETTINGS_CONFLICT;
    if (p->repairing && !settings_sync(j->active)) return SETTINGS_IO;
    for (int i = p->count - 1; i >= 0; --i) {
        if (!settings_apply_decision(j, p, i)) return SETTINGS_IO;
    }
    if (!settings_unchanged(j, p) || !settings_remove(j, j->active)) return SETTINGS_IO;
    return SETTINGS_ROLLED_BACK;
}

/* The lock inode is permanent. The caller releases it after the first read,
 * including on error. Only a writer may create the profile directories. */
static inline enum settings_result settings_begin(settings_journal_t *j, const char *dir,
                                                  const char *home, settings_plan_t *plan) {
    char lock[256];
    struct stat st;
    memset(plan, 0, sizeof(*plan));
    if (getuid() != geteuid() || getgid() != getegid()) return SETTINGS_OWNER;
    char profile[256];
    if (session_profile_path(home, profile, 0) || strcmp(profile, dir) || szpont_lversion(dir, &plan->directory))
        return SETTINGS_OWNER;
    strcpy(plan->home, home);
    if (strlen(dir) + sizeof("/.settings.committed") > sizeof(lock)) return SETTINGS_IO;
    strcat(strcpy(j->active, dir), "/.settings.journal");
    strcat(strcpy(j->committed, dir), "/.settings.committed");
    strcat(strcpy(j->proof, dir), "/.settings.proof");
    strcat(strcpy(lock, dir), "/.settings.lock");
    j->lock = open(lock, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
    if (j->lock < 0 || fstat(j->lock, &st)) return errno == EACCES ? SETTINGS_OWNER : SETTINGS_IO;
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 07022) || st.st_nlink != 1) return SETTINGS_OWNER;
    if (flock(j->lock, LOCK_EX | LOCK_NB))
        return errno == EAGAIN || errno == EBUSY ? SETTINGS_BUSY : SETTINGS_IO;
    if (fversion(j->lock, &plan->lock_version) || !settings_matches(lock, &plan->lock_version)) return SETTINGS_IO;
    return settings_inspect(j, dir, home, plan);
}

static inline enum settings_result settings_open_profile(settings_journal_t *j, const char *dir,
                                                         const char *home, int startup) {
    /* The bounded dynamic plan can exceed the default pthread stack. */
    settings_plan_t *plan = (settings_plan_t *)malloc(sizeof(*plan));
    if (!plan) return SETTINGS_IO;
    enum settings_result result = settings_begin(j, dir, home, plan);
    if (startup) result = settings_replay(j, plan, result);
    else if (result == SETTINGS_ACTIVE || result == SETTINGS_COMMITTED) result = SETTINGS_PENDING;
    if (result == SETTINGS_CONFLICT) result = SETTINGS_PENDING;
    free(plan->log.bytes);
    free(plan);
    return result;
}

static inline int settings_read_config(const char *home, const char *dir, char root[221]) {
    char path[256];
    settings_snapshot_t s;
    root[0] = 0;
    strcat(strcpy(path, dir), "/.settings.xdg");
    if (!settings_capture(path, 220, &s)) return -1;
    if (!s.bytes) return 0;
    s.bytes[s.st.st_size] = 0;
    int valid = s.st.st_uid == geteuid() && !(s.st.st_mode & 0022) &&
                strlen(s.bytes) == (size_t)s.st.st_size && settings_config_root(home, s.bytes, SETTINGS_EXISTING);
    if (valid) strcpy(root, s.bytes);
    free(s.bytes);
    return valid ? 0 : -1;
}

static inline int settings_export_config(const char *home, const char *dir) {
    char root[221];
    if (settings_read_config(home, dir, root)) return -1;
    return *root ? setenv("XDG_CONFIG_HOME", root, 1) : 0;
}

/* A fresh directory inside this login's private runtime is discarded on
 * logout. Keep HOME for documents, but isolate all XDG profile consumers. */
static inline int settings_system_session(void) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char dir[160];
    if (!runtime || *runtime != '/' || getuid() != geteuid() || getgid() != getegid() ||
        snprintf(dir, sizeof(dir), "%s/system-config", runtime) >= (int)sizeof(dir) ||
        mkdir(dir, 0700) || setenv("XDG_CONFIG_HOME", dir, 1) ||
        setenv("SZPONT_SYSTEM_ONLY", "1", 1)) return -1;
    return load_system_session_settings();
}

/* Preserve the original 0/1 interface for su and the graphical greeter. */
enum settings_login_mode { SETTINGS_BEST_EFFORT, SETTINGS_GRAPHICAL, SETTINGS_CONSOLE };

/* Positive results are recoverable profile failures, never login success.
 * Retry starts a new inspection under the same nonblocking writer lock. */
static inline int settings_login_capture(const char *home, int mode, session_update_t *activated) {
    if (activated) memset(activated, 0, sizeof(*activated));
    char dir[256];
    const int optional = mode == SETTINGS_BEST_EFFORT;
    if (getuid() != geteuid() || getgid() != getegid()) { errno = EACCES; return -1; }
    if (unsetenv("SZPONT_SYSTEM_ONLY") || unsetenv("XDG_CONFIG_HOME")) return -1;
    if (session_profile_path(home, dir, 0)) {
        if (errno == ENOENT || optional) return load_system_session_settings();
        return errno == EACCES ? SETTINGS_OWNER : SETTINGS_IO;
    }
    settings_journal_t j;
    memset(&j, 0, sizeof(j));
    j.lock = -1;
    settings_plan_t *plan = (settings_plan_t *)malloc(sizeof(*plan));
    if (!plan) return optional ? load_system_session_settings() : SETTINGS_IO;
    enum settings_result result = settings_begin(&j, dir, home, plan);
    result = settings_replay(&j, plan, result);
    free(plan->log.bytes);
    free(plan);
    if (result == SETTINGS_ROLLED_BACK) result = SETTINGS_OK;
    session_settings_t region;
    session_update_t source;
    memset(&source, 0, sizeof(source));
    if (result == SETTINGS_OK) {
        int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int error = fd < 0 || session_begin_profile(home, fd, &source, &region) ? errno :
                    source.base.filesystem ? 0 : ENOENT;
        if (fd >= 0) close(fd);
        source.dir = -1;
        if (error) {
            memset(&source.base, 0, sizeof(source.base));
            if (error == ENOENT || optional) region = session_system_settings();
            else if (error == EINVAL) result = SETTINGS_BAD_PROFILE;
            else if (error == EAGAIN || error == EBUSY) result = SETTINGS_BUSY;
            else result = error == EACCES ? SETTINGS_OWNER : SETTINGS_IO;
        }
    }
    if (result == SETTINGS_OK && settings_export_config(home, dir)) result = SETTINGS_IO;
    if (j.lock >= 0) close(j.lock);
    if (result == SETTINGS_OK) {
        if (activate_session_settings(&region)) return -1;
        if (activated && source.base.filesystem) *activated = source;
        return 0;
    }
    if (optional) return load_system_session_settings();
    errno = result == SETTINGS_BUSY ? EBUSY : result == SETTINGS_OWNER ? EACCES : EIO;
    return (int)result;
}

static inline int settings_login(const char *home, int mode) {
    return settings_login_capture(home, mode, NULL);
}

#ifdef __cplusplus
}
#endif
#endif
