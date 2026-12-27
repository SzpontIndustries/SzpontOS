/* Per-operand write-ahead records. Share Szponter's directory lock, but never
 * write its undo history. Only the final .trashinfo is visible to readers. */
#ifndef RM_TRASH_RECOVERY_H
#define RM_TRASH_RECOVERY_H

#include <stddef.h>
#include <sys/file.h>
#include <sys/statvfs.h>

enum recovery_action { LIST, RESUME, ROLLBACK };
typedef struct {
    entry_t dir;
    int fd;
} journal_t;

/* Fixed-size, pointer-free LP64 format. An empty metadata version means that
 * publication is forbidden, even if the reserved name happens to exist. */
typedef struct {
    unsigned long format, cookie;
    file_version_t source, parent, root, files, info, metadata;
    char path[PATH_CAP], volume[PATH_CAP], leaf[NAME_CAP], id[17];
    unsigned char shared, directory;
    unsigned long checksum;
} intent_t;

typedef struct {
    intent_t intent;
    trash_t trash;
    entry_t src, parent, log, record, stage;
    char id[17], dst[PATH_CAP];
} trash_move_t;

static bool identity(file_version_t a, file_version_t b) {
    a.changes = b.changes;
    return same(&a, &b);
}

static int open_journal(journal_t *j, entry_t *src, bool create) {
    char state[PATH_CAP];
    int error = xdg_path(state, "XDG_STATE_HOME", ".local/state");
    if (!error) error = join_path(j->dir.path, state, "szponter");
    if (error) return error;
    if (src && (inside(j->dir.path, src->path) || inside(src->path, j->dir.path))) return EINVAL;
    if (!create) {
        error = check_prefixes(j->dir.path);
        if (error) return error;
        if (szpont_lversion(j->dir.path, &j->dir.version)) return errno;
    }
    entry_t unrelated = {0};
    error = walk_directory(&j->dir, j->dir.path, src ? src->parent : create ? &unrelated : NULL);
    if (!error) error = pin_directory(&j->dir, &j->fd);
    if (!error && flock(j->fd, LOCK_EX | LOCK_NB)) error = errno == EAGAIN ? EBUSY : errno;
    return error ? error : verify(&j->dir);
}

static int transfer_bytes(int fd, void *buffer, size_t length, bool writing) {
    char *p = buffer;
    while (length) {
        ssize_t n = writing ? write(fd, p, length) : read(fd, p, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EIO;
        p += n;
        length -= n;
    }
    return 0;
}

static int private_file(int fd, size_t size) {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077))
        return EACCES;
    return st.st_size == (off_t)size ? 0 : EINVAL;
}

/* Volatile inode generations can repeat after boot. Use the same tmpfs
 * session token as Szponter, including when state lives on persistent media. */
static int check_boot(intent_t *in, entry_t *parent) {
    if (in->source.filesystem >> 63) return 0;
    char path[64];
    snprintf(path, sizeof(path), "/tmp/.szponter-boot-%u", (unsigned)geteuid());
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    bool fresh = fd < 0 && errno == ENOENT && parent;
    if (fresh) fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return errno;
    if (fresh && !strcmp(parent->path, "/tmp")) ++parent->version.changes;
    struct statfs fs;
    unsigned long cookie = 0;
    int error = private_file(fd, fresh ? 0 : sizeof(cookie));
    if (!error && fstatfs(fd, &fs)) error = errno;
    if (!error && fs.f_type != 0x01021994) error = EAGAIN;
    if (!error && fresh && getentropy(&cookie, sizeof(cookie))) error = errno;
    if (!error) error = transfer_bytes(fd, &cookie, sizeof(cookie), fresh);
    if (close(fd) && !error) error = errno;
    if (error) return error;
    if (!cookie || (!parent && cookie != in->cookie)) return EAGAIN;
    in->cookie = cookie;
    return 0;
}

static unsigned long intent_checksum(const intent_t *in) {
    const unsigned char *p = (const unsigned char *)in;
    unsigned long hash = 14695981039346656037UL;
    for (size_t i = 0; i < offsetof(intent_t, checksum); ++i)
        hash = (hash ^ p[i]) * 1099511628211UL;
    return hash;
}

static int log_path(journal_t *j, trash_move_t *m) {
    char name[32];
    snprintf(name, sizeof(name), m->intent.format == 2 ? "restore-%s.intent" : "rm-%s.intent", m->id);
    return join_path(m->log.path, j->dir.path, name);
}

static int update_log(journal_t *j, trash_move_t *m, const entry_t *temp) {
    for (int i = 0; i < 8; ++i) {
        unsigned long epoch = szpont_tree_epoch();
        file_version_t dir;
        int error = check_prefixes(j->dir.path);
        if (error) return error;
        if (szpont_lversion(j->dir.path, &dir)) return errno;
        if (!epoch || !identity(dir, j->dir.version)) return EAGAIN;
        entry_t *log = &m->log;
        if (!szpont_publish_sibling(temp ? temp->path : log->path, temp ? log->path : NULL,
                temp ? &temp->version : &log->version,
                temp && log->version.filesystem ? &log->version : NULL, &dir, epoch)) {
            if (temp) log->version = temp->version;
            return fsync(j->fd) ? errno : 0;
        }
        error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
    }
    return EAGAIN;
}

static int save_intent(journal_t *j, trash_move_t *m) {
    entry_t temp = {0};
    unsigned long key;
    if (getentropy(&key, sizeof(key))) return errno;
    char name[32];
    snprintf(name, sizeof(name), ".rm-%016lx.tmp", key);
    int error = join_path(temp.path, j->dir.path, name);
    if (error) return error;
    int fd = open(temp.path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return errno;
    m->intent.checksum = intent_checksum(&m->intent);
    error = private_file(fd, 0);
    if (!error) error = transfer_bytes(fd, &m->intent, sizeof(m->intent), true);
    if (!error && fsync(fd)) error = errno;
    if (fversion(fd, &temp.version) && !error) error = errno;
    if (close(fd) && !error) error = errno;
    if (!error) error = update_log(j, m, &temp);
    if (error && temp.version.filesystem)
        szpont_publish_file(temp.path, NULL, 0, &temp.version, NULL);
    return error;
}

static int sync_directory(const entry_t *dir) {
    int fd = -1;
    int error = pin_directory(dir, &fd);
    if (!error && fsync(fd)) error = errno;
    if (fd >= 0 && close(fd) && !error) error = errno;
    return error;
}

static int stage_path(trash_move_t *m) {
    char name[32];
    snprintf(name, sizeof(name), ".rm-%s.part", m->id);
    return join_path(m->stage.path, m->trash.info.path, name);
}

static int stage_info(journal_t *j, trash_move_t *m) {
    trash_t *t = &m->trash;
    const char *original = m->src.path;
    if (*t->volume) original += t->volume[1] ? strlen(t->volume) + 1 : 1;
    char data[PATH_CAP * 3 + 80];
    int error = trash_record(original, data, sizeof(data));
    if (!error) error = verify_chain(&m->src);
    if (!error) error = walk_directory(&t->info, t->root.path, NULL);
    if (error) return error;
    int fd = open(m->stage.path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return errno;
    ++t->info.version.changes;
    error = write_info(fd, &m->stage, t, data);
    if (close(fd) && !error) error = errno;
    if (!error) error = sync_directory(&t->info);
    if (error) {
        if (m->stage.version.filesystem) discard_info(&m->stage, m->dst, &m->src, t);
        return error;
    }
    m->record.version = m->intent.metadata = m->stage.version;
    entry_t planned = m->log;
    error = save_intent(j, m);
    /* ENOSPC before replacement leaves the original plan retryable. Never
     * undo staging if the new revision might already be visible. */
    if (error && !verify(&planned)) discard_info(&m->stage, m->dst, &m->src, t);
    return error;
}

static int expose_info(trash_move_t *m) {
    trash_t *t = &m->trash;
    for (int i = 0; i < 8; ++i) {
        unsigned long epoch = szpont_tree_epoch();
        int error = verify_chain(&m->src);
        if (!error) error = walk_directory(&t->info, t->root.path, NULL);
        if (!error) error = walk_directory(&t->files, t->root.path, NULL);
        if (error) return error;
        struct stat st;
        if (!epoch || !lstat(m->dst, &st)) return EAGAIN;
        if (errno != ENOENT) return errno;
        if (!szpont_publish_sibling(m->stage.path, m->record.path, &m->record.version,
                                    NULL, &t->info.version, epoch)) {
            file_version_t v;
            if (szpont_lversion(t->info.path, &v)) return errno;
            if (!identity(v, t->info.version)) return EAGAIN;
            t->info.version = v;
            return 0;
        }
        error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
    }
    return EAGAIN;
}

/* The rename itself is the commit point. Both paths below use pinned
 * directories; a retry after publication performs only the barriers. */
static int finish_move(journal_t *j, trash_move_t *m, bool published) {
    int from = -1, to = -1;
    int error = sync_directory(&m->trash.info);
    if (!error) error = pin_directory(&m->parent, &from);
    if (!error) error = pin_directory(&m->trash.files, &to);
    if (!error && !published) error = publish_trash(&m->src, &m->trash, &m->record, m->dst);
    if (to >= 0 && fsync(to) && !error) error = errno;
    if (from >= 0 && fsync(from) && !error) error = errno;
    if (to >= 0 && close(to) && !error) error = errno;
    if (from >= 0 && close(from) && !error) error = errno;
    return error ? error : update_log(j, m, NULL);
}

static int start_move(journal_t *j, trash_move_t *m, entry_t *src) {
    trash_t *t = &m->trash;
    intent_t *in = &m->intent;
    in->format = 1;
    in->source = src->version;
    int error = check_boot(in, src->parent);
    if (!error) error = select_trash(t, src);
    if (!error) error = verify_chain(src);
    if (!error) error = reserve_info(t, strrchr(src->path, '/') + 1, m->dst, &m->record);
    if (error) return error;
    unsigned long key;
    if (getentropy(&key, sizeof(key))) return errno;
    snprintf(m->id, sizeof(m->id), "%016lx", key);
    strcpy(in->id, m->id);
    strcpy(in->path, src->path);
    strcpy(in->volume, t->volume);
    strcpy(in->leaf, strrchr(m->dst, '/') + 1);
    in->shared = !!*t->shared;
    in->directory = src->directory;
    in->parent = src->parent->version;
    in->root = t->root.version;
    in->info = t->info.version;
    in->files = t->files.version;
    m->parent = *src->parent;
    m->src = *src;
    m->src.parent = &m->parent;
    error = log_path(j, m);
    if (!error) error = stage_path(m);
    if (!error) error = save_intent(j, m);
    if (!error) error = stage_info(j, m);
    if (!error) error = expose_info(m);
    return error ? error : finish_move(j, m, false);
}

static bool canonical(const char *path) {
    if (!memchr(path, 0, PATH_CAP) || *path != '/' || !fits(path)) return false;
    char copy[PATH_CAP];
    strcpy(copy, path);
    normalize(copy);
    return !strcmp(path, copy);
}

static bool valid_id(const char *id) {
    return strlen(id) == 16 && strspn(id, "0123456789abcdef") == 16;
}

static int load_intent(journal_t *j, trash_move_t *m, const char *id, unsigned format) {
    if (!valid_id(id)) return EINVAL;
    m->intent.format = format;
    strcpy(m->id, id);
    int error = log_path(j, m);
    if (error) return error;
    intent_t *in = &m->intent;
    int fd = open(m->log.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno;
    error = private_file(fd, sizeof(*in));
    if (!error && fversion(fd, &m->log.version)) error = errno;
    if (!error) error = transfer_bytes(fd, in, sizeof(*in), false);
    if (close(fd) && !error) error = errno;
    if (!error) error = verify(&m->log);
    if (error) return error;
    if (in->format != format || in->checksum != intent_checksum(in) || memcmp(id, in->id, 17) ||
        !canonical(in->path) || !in->path[1] || reserved(in->path) ||
        inside(in->path, j->dir.path) || inside(j->dir.path, in->path) ||
        (*in->volume && !canonical(in->volume)) || in->shared > 1 || in->directory > 1 ||
        !memchr(in->leaf, 0, NAME_CAP) || !*in->leaf || dot(in->leaf) || strchr(in->leaf, '/') ||
        !in->source.filesystem || in->source.filesystem != in->parent.filesystem) return EINVAL;
    return 0;
}

/* Reconstruct the original location, never select a fallback or create
 * directories on the underlying mount point when a volume is offline. */
static int reopen_move(trash_move_t *m) {
    intent_t *in = &m->intent;
    trash_t *t = &m->trash;
    int error = check_boot(in, NULL);
    if (error) return error;
    m->src.parent = &m->parent;
    m->src.version = in->source;
    strcpy(m->src.path, in->path);
    strcpy(m->parent.path, in->path);
    parent_path(m->parent.path);
    strcpy(t->volume, in->volume);
    if (*t->volume) {
        if (t->volume[1] && !inside(m->parent.path, t->volume)) return EINVAL;
        char name[32];
        snprintf(name, sizeof(name), in->shared ? "%u" : ".Trash-%u", (unsigned)geteuid());
        if (in->shared) error = join_path(t->shared, t->volume, ".Trash");
        if (!error) error = join_path(t->root.path, in->shared ? t->shared : t->volume, name);
    } else {
        char data[PATH_CAP];
        error = xdg_path(data, "XDG_DATA_HOME", ".local/share");
        if (!error) error = join_path(t->root.path, data, "Trash");
    }
    if (error) return error;
    if (inside(in->path, t->root.path) || inside(t->root.path, in->path)) return EINVAL;
    error = check_prefixes(m->parent.path);
    if (!error && szpont_lversion(m->parent.path, &m->parent.version)) error = errno;
    if (!error && m->parent.version.filesystem != in->source.filesystem) error = ENODEV;
    if (!error && !identity(m->parent.version, in->parent)) error = EAGAIN;
    if (!error) error = check_shared(t, in->source.filesystem);
    if (!error) error = join_path(t->files.path, t->root.path, "files");
    if (!error) error = join_path(t->info.path, t->root.path, "info");
    entry_t *dirs[] = {&t->root, &t->files, &t->info};
    file_version_t saved[] = {in->root, in->files, in->info};
    for (int i = 0; !error && i < 3; ++i) {
        entry_t *dir = dirs[i];
        if (szpont_lversion(dir->path, &dir->version)) return errno;
        if (dir->version.filesystem != in->source.filesystem) return ENODEV;
        if (!identity(dir->version, saved[i])) return EAGAIN;
        error = walk_directory(dir, t->root.path, NULL);
    }
    if (!error) error = join_path(m->dst, t->files.path, in->leaf);
    char name[NAME_CAP + 12];
    snprintf(name, sizeof(name), "%s.trashinfo", in->leaf);
    if (!error) error = join_path(m->record.path, t->info.path, name);
    m->stage.version = m->record.version = in->metadata;
    return error || in->format == 2 ? error : stage_path(m);
}

static int slot(const char *path, const file_version_t *expected, bool *present) {
    file_version_t actual;
    *present = !szpont_lversion(path, &actual);
    if (!*present) return errno == ENOENT ? 0 : errno;
    return same(&actual, expected) ? 0 : EAGAIN;
}

enum move_state { PLANNED, STAGED, ORPHAN, MOVED, RESTORED, DELETED };

static int inspect_move(trash_move_t *m, enum move_state *state) {
    unsigned long epoch = szpont_tree_epoch();
    bool source, destination, record, stage;
    int error = reopen_move(m);
    if (!error) error = slot(m->record.path, &m->record.version, &record);
    if (!error) error = slot(m->stage.path, &m->stage.version, &stage);
    if (error) return error;
    /* Ext2 edits '..' once per cross-directory move. tmpfs preserves the
     * version. The two-change case is only valid for a completed restore. */
    file_version_t moved = m->src.version, restored = m->src.version;
    if (m->intent.directory && (moved.filesystem >> 63)) {
        ++moved.changes;
        restored.changes += 2;
    }
    error = slot(m->src.path, &m->src.version, &source);
    if (error == EAGAIN && !record && !stage && m->intent.metadata.filesystem)
        error = slot(m->src.path, &restored, &source);
    if (!error) error = slot(m->dst, &moved, &destination);
    if (error) return error;
    if (!epoch || epoch != szpont_tree_epoch() || (source && destination) || (record && stage))
        return EAGAIN;
    if (!m->intent.metadata.filesystem) {
        if (!source) return EAGAIN;
        *state = PLANNED;
    } else if (destination) {
        if (!record) return EAGAIN;
        *state = MOVED;
    } else if (!record && !stage) {
        /* Szponter has consumed the pair (or rollback unlinked the sidecar).
         * Absence is never permission to recreate a ready reservation. */
        *state = source ? RESTORED : DELETED;
    } else {
        if (!source) return EAGAIN;
        *state = stage ? STAGED : ORPHAN;
    }
    return 0;
}

static int recover_one(journal_t *j, const char *id, enum recovery_action action) {
    trash_move_t m = {0};
    enum move_state state;
    int error = load_intent(j, &m, id, 1);
    if (error) return report("read Trash intent", id, error);
    error = inspect_move(&m, &state);
    static const char *const labels[] = {"planned", "staged", "orphan .trashinfo", "moved; pending fsync",
                                         "resolved: restored or cancelled", "resolved: removed"};
    const char *label = error == ENODEV || error == ENOENT || error == EXDEV ? "volume or directory unavailable" :
                        error ? "conflict or unreadable" : labels[state];
    if (printf("%s  %s  '%s' -> '%s'\n", id, label, m.intent.path, m.intent.leaf) < 0) return -1;
    if (error) return report("inspect Trash intent", id, error);
    if (action == LIST) return 0;
    if (state >= MOVED) {
        /* Even rollback must not take back an already visible document. */
        error = finish_move(j, &m, true);
    } else if (action == ROLLBACK) {
        if (state != PLANNED) {
            error = discard_info(state == STAGED ? &m.stage : &m.record, m.dst, &m.src, &m.trash);
            if (!error) {
                ++m.trash.info.version.changes;
                error = sync_directory(&m.trash.info);
            }
        }
        if (!error) error = update_log(j, &m, NULL);
    } else {
        /* A prior intent replacement may have returned a directory fsync
         * error. Confirm it before making either name visible. */
        if (fsync(j->fd)) error = errno;
        if (!error && state == ORPHAN && !same(&m.parent.version, &m.intent.parent) &&
            !same(&m.trash.files.version, &m.intent.files)) {
            /* A restore may have moved the document back but not yet removed
             * its metadata. Do not silently undo that decision. */
            error = EAGAIN;
        }
        if (!error && state == PLANNED) error = stage_info(j, &m);
        if (!error && state != ORPHAN) error = expose_info(&m);
        if (!error) error = finish_move(j, &m, false);
    }
    return error ? report("resolve Trash intent", id, error) : 0;
}

static int recover_trash(enum recovery_action action, int count, char **ids) {
    journal_t j = {.fd = -1};
    int error = open_journal(&j, NULL, false);
    int status = 0;
    if (error) {
        if (action != LIST || error != ENOENT) status = report("open Trash journal", j.dir.path, error);
    } else if (action != LIST) {
        for (int i = 0; i < count; ++i)
            if (recover_one(&j, ids[i], action)) status = 1;
    } else {
        DIR *dir = fdopendir(j.fd);
        if (!dir) status = report("list Trash journal", j.dir.path, errno);
        else {
            for (;;) {
                errno = 0;
                struct dirent *d = readdir(dir);
                if (!d) {
                    if (errno == EINTR) continue;
                    if (errno) status = report("list Trash journal", j.dir.path, errno);
                    break;
                }
                const char *name = d->d_name;
                if (strlen(name) != 26 || strncmp(name, "rm-", 3) || strcmp(name + 19, ".intent")) continue;
                char id[17] = {0};
                memcpy(id, name + 3, 16);
                if (recover_one(&j, id, LIST)) status = 1;
            }
            if (closedir(dir)) status = 1;
            j.fd = -1;
        }
    }
    if (j.fd >= 0 && close(j.fd)) status = 1;
    return status || fflush(stdout) || ferror(stdout);
}

#endif
