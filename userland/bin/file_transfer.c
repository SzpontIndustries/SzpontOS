/* Native cp/mv. A new subtree is published with one guarded rename. */
#include "file_transfer.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* Match the VFS path and component limits before any syscall can truncate. */
typedef char Path[256];
typedef file_version_t Version;
typedef struct Entry Entry;
typedef struct Binding Binding;
struct Binding {
    Version *version;
    const char *path;
    const Entry *source_tree;
    Binding *next;
    Entry *last_output;
};
struct Entry {
    Path src, dst, tmp;
    struct stat st;
    Version original, copy, folder, source_folder, dest;
    mode_t dest_mode;
    uint64_t reclaim_blocks;
    bool reclaim_inode;
    bool skip, up_to_date, started, is_backup, prefix;
    enum { UNPUBLISHED, AMBIGUOUS, PUBLISHED } publication;
    enum { UNSYNCED, DURABLE } durability;
    enum { RETAINED, PARTIAL, REMOVAL_UNKNOWN, REMOVED, REMOVAL_SYNCED } removal;
    Entry *backup;
    Binding input, output;
    Entry *parent, *child, *next, *previous, *owner;
    Entry *space_next, *link_next, *stage_root, *shared;
    Entry *previous_alias;
    unsigned journal_index;
};

typedef struct {
    Entry root;
    Path source, target; /* Resolved parents, without following leaf links. */
    bool invalid;
} Operation;

static struct {
    const char *name;
    bool move, recursive, preserve, backup, numbered, dry_run, verify, update, parents, guarded, journal;
    Path base_path;
    Version base;
    enum { SPARSE_AUTO, SPARSE_ALWAYS, SPARSE_NEVER } sparse;
    const Entry *failed;
    char policy;
    mode_t mask;
} opt;

#define RETRY(call) ({ __typeof__(call) rc_; do { rc_ = (call); } while (rc_ < 0 && errno == EINTR); rc_; })

/* Helpers return zero or a saved errno, including across cleanup and close. */
static int finish(int fd, int error) {
    return close(fd) && !error ? errno : error;
}

static int directory_version(const char *path, Version *v) {
    int fd = RETRY(open(path, O_RDONLY | O_DIRECTORY | (opt.guarded || opt.journal ? O_NOFOLLOW : 0)));
    if (fd < 0) return errno;
    return finish(fd, RETRY(fversion(fd, v)) ? errno : 0);
}

static bool identical(Version a, Version b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

static int verify(const char *path, int fd, Version expected) {
    Version now;
    if (RETRY(fd < 0 ? szpont_lversion(path, &now) : fversion(fd, &now))) return errno;
    return identical(now, expected) && now.changes == expected.changes ? 0 : EAGAIN;
}

static const char *leaf(const char *path) {
    return strrchr(path, '/') + 1;
}

/* Keep move records on one line, including names read from find -print0. */
typedef char DisplayPath[4 * sizeof(Path)];
static const char *display(DisplayPath out, const char *path) {
    if (!opt.move && !opt.journal) return path;
    static const char hex[] = "0123456789abcdef";
    char *p = out;
    for (; *path; ++path) {
        unsigned char ch = *path;
        if (ch < 32 || ch == 127 || ch == '\\' || ch == '\'') {
            *p++ = '\\'; *p++ = 'x';
            *p++ = hex[ch >> 4]; *p++ = hex[ch & 15];
        } else *p++ = ch;
    }
    *p = 0;
    return out;
}

static void parent_path(Path path) {
    char *slash = strrchr(path, '/');
    slash[slash == path] = 0;
}

static int append(Path path, const char *name) {
    size_t n = strlen(path), len = strlen(name);
    unsigned depth = 0;
    for (const char *p = path; *p; ++p)
        if (*p == '/' && ++depth >= 64) return ENAMETOOLONG;
    if (!len || strchr(name, '/')) return EINVAL;
    if (len >= 128 || n + (n > 1) + len >= sizeof(Path)) return ENAMETOOLONG;
    if (n > 1) path[n++] = '/';
    memcpy(path + n, name, len + 1);
    return 0;
}

static int components(Path path, const char *arg, bool beneath) {
    if (!*arg) return ENOENT;
    while (*arg) {
        if (*arg == '/') { ++arg; continue; }
        const char *end = strchr(arg, '/');
        size_t len = end ? (size_t)(end - arg) : strlen(arg);
        char part[128];
        if (len >= sizeof(part)) return ENAMETOOLONG;
        memcpy(part, arg, len);
        part[len] = 0;
        arg += len;
        if (!strcmp(part, "..")) {
            if (beneath) return EINVAL;
            parent_path(path);
        } else if (strcmp(part, ".")) {
            int error = append(path, part);
            if (error) return error;
        }
    }
    return 0;
}

static int absolute(Path path, const char *arg) {
    if (*arg == '/') strcpy(path, "/");
    else if (!getcwd(path, sizeof(Path))) return errno;
    return components(path, arg, opt.parents);
}

/* O_NOFOLLOW covers only the last component. Check every ancestor as well,
 * including those above the directory explicitly chosen by the caller. */
static int plain_directories(const char *path) {
    Path part;
    strcpy(part, path);
    for (char *p = part + 1; ; ++p) {
        if (*p && *p != '/') continue;
        char saved = *p;
        *p = 0;
        struct stat st;
        if (RETRY(lstat(part, &st))) return errno;
        if (S_ISLNK(st.st_mode)) return ELOOP;
        if (!S_ISDIR(st.st_mode)) return ENOTDIR;
        if (!saved) return 0;
        *p = saved;
    }
}

/* Existing merge directories may change counters as siblings are installed,
 * but never identity. Publication repeats this walk inside the epoch guard. */
static int check_route(const Entry *e) {
    if (!opt.guarded && !opt.journal) return 0;
    int error = opt.guarded ? plain_directories(opt.base_path) : 0;
    if (!error && opt.journal && !e->parent) {
        Path folder;
        strcpy(folder, e->dst);
        parent_path(folder);
        error = plain_directories(folder);
    }
    if (!error && (opt.move || opt.journal) && !e->parent) {
        Path folder;
        strcpy(folder, e->src);
        parent_path(folder);
        error = plain_directories(folder);
    }
    Version now;
    if (error || !opt.guarded) return error;
    if (RETRY(szpont_lversion(opt.base_path, &now))) return errno;
    if (!identical(now, opt.base)) return EAGAIN;
    for (const Entry *p = e->parent; p; p = p->parent) {
        if (!p->dest.filesystem) continue;
        if (RETRY(szpont_lversion(p->dst, &now))) return errno;
        if (!identical(now, p->dest)) return EAGAIN;
    }
    return 0;
}

static int check_source(const Entry *e) {
    if (!e->prefix) return verify(e->src, -1, e->original);
    /* Only selected children belong to the snapshot. In particular the
     * output directory may itself be an ancestor of a selected file. */
    Version now;
    if (RETRY(szpont_lversion(e->src, &now))) return errno;
    return identical(now, e->original) ? 0 : EAGAIN;
}

static void release(Entry *e) {
    while (e) {
        Entry *next = e->next;
        release(e->child);
        free(e->backup);
        free(e);
        e = next;
    }
}

static int inspect(Entry *e) {
    if (RETRY(szpont_lversion(e->src, &e->original)) || RETRY(lstat(e->src, &e->st))) return errno;
    if (e->st.st_ino != e->original.inode) return EAGAIN;
    if (e->parent && e->original.filesystem != e->parent->original.filesystem) return EXDEV;
    if (!S_ISDIR(e->st.st_mode) && !S_ISREG(e->st.st_mode) && !S_ISLNK(e->st.st_mode)) return ENOTSUP;
    return verify(e->src, -1, e->original);
}

/* Close each directory before descending. Never enumerate a tree while
 * deleting it, or follow a symlink encountered during traversal. */
static int snapshot(Entry *e, Version destination, Version parent, bool rename) {
    if (!S_ISDIR(e->st.st_mode)) return 0;
    if (identical(e->original, parent) || identical(e->original, destination)) return EINVAL;
    int fd = RETRY(open(e->src, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return errno;
    DIR *dir = fdopendir(fd);
    if (!dir) return finish(fd, errno ? errno : ENOMEM);
    int error = verify(NULL, fd, e->original);
    Entry **tail = &e->child;
    while (!error) {
        errno = 0;
        struct dirent *d = readdir(dir);
        if (!d) {
            if (errno == EINTR) continue;
            error = errno;
            break;
        }
        if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, "..")) continue;
        Entry *child = calloc(1, sizeof(*child));
        if (!child) { error = ENOMEM; break; }
        *tail = child;
        tail = &child->next;
        child->parent = e;
        strcpy(child->src, e->src);
        strcpy(child->dst, e->dst);
        error = append(child->src, d->d_name);
        if (!error) error = append(child->dst, d->d_name);
    }
    if (closedir(dir) && !error) error = errno;
    if (!error && opt.move && !rename && e->child &&
        RETRY(access(e->src, W_OK | X_OK))) error = errno;
    for (Entry *c = e->child; !error && c; c = c->next) {
        error = inspect(c);
        if (!error) error = snapshot(c, destination, parent, rename);
        if (error && !opt.failed) opt.failed = c;
    }
    return error ? error : verify(e->src, -1, e->original);
}

enum MetadataStep { SET_OWNER, SET_MODE, SET_TIMES };
static int record_metadata(Entry *e, enum MetadataStep step);

static int finalize(Entry *e, int fd) {
    struct stat st;
    int error = verify(NULL, fd, e->copy);
    if (error) return error;
    if (RETRY(fstat(fd, &st))) return errno;
    if (S_ISREG(st.st_mode) && st.st_size != e->st.st_size) return EIO;
    /* A backup belongs to the caller. Never transplant set-id bits or
     * expose the old document to a different group. */
    bool preserve = opt.preserve && !e->is_backup;
    mode_t mode = e->is_backup ? 0600 : e->st.st_mode & (preserve ? 07777 : (0777 & ~opt.mask));
    if (preserve && (st.st_uid != e->st.st_uid || st.st_gid != e->st.st_gid)) {
        if (!geteuid()) {
            if ((error = record_metadata(e, SET_OWNER))) return error;
            if (RETRY(fchown(fd, e->st.st_uid, e->st.st_gid))) return errno;
            ++e->copy.changes;
        } else mode &= ~(S_ISUID | S_ISGID);
    }
    if ((st.st_mode & 07777) != mode) {
        if (opt.journal && RETRY(fsync(fd))) return errno;
        if ((error = record_metadata(e, SET_MODE))) return error;
        if (RETRY(fchmod(fd, mode))) return errno;
        ++e->copy.changes;
    }
    if (preserve) {
        struct timespec times[] = {e->st.st_atim, e->st.st_mtim};
        if (opt.journal && RETRY(fsync(fd))) return errno;
        if ((error = record_metadata(e, SET_TIMES))) return error;
        if (RETRY(futimens(fd, times))) return errno;
        ++e->copy.changes;
    }
    if (RETRY(fsync(fd))) return errno;
    return verify(NULL, fd, e->copy);
}

/* Flush before reading back the entire logical file, including holes.
 * Reads on either volume may complete in different sized chunks. */
static int compare_bytes(int in, int out, off_t size) {
    char a[16384], b[sizeof(a)];
    if (RETRY(fsync(out))) return errno;
    for (off_t pos = 0; pos < size;) {
        size_t count = size - pos < (off_t)sizeof(a) ? (size_t)(size - pos) : sizeof(a);
        ssize_t n = RETRY(pread(in, a, count, pos));
        if (n <= 0) return n ? errno : EIO;
        for (ssize_t done = 0; done < n;) {
            ssize_t got = RETRY(pread(out, b + done, n - done, pos + done));
            if (got <= 0) return got ? errno : EIO;
            done += got;
        }
        if (memcmp(a, b, n)) return EIO;
        pos += n;
    }
    return 0;
}

static int write_data(Entry *e, int out, const char *data, size_t count) {
    while (count) {
        ssize_t n = RETRY(write(out, data, count));
        if (n <= 0) return n ? errno : EIO;
        ++e->copy.changes;
        data += n;
        count -= n;
    }
    return 0;
}

static const char zeros[4096];

/* Only skip bytes in the fresh, exclusive staging inode. Defer positioning
 * until data follows, so a trailing gap needs just one size change. */
static int fill_gap(Entry *e, int out, off_t start, off_t end, bool *sparse) {
    if (end == e->st.st_size) {
        if (!RETRY(ftruncate(out, end))) {
            ++e->copy.changes;
            return 0;
        }
    } else {
        off_t pos = RETRY(lseek(out, end, SEEK_SET));
        if (pos >= 0) return pos == end ? 0 : EIO;
    }
    int error = errno;
    if (error != ESPIPE && error != EINVAL && error != ENOTSUP && error != ENOSYS) return error;
    /* Neither a failed seek nor ftruncate advances the file offset. */
    *sparse = false;
    while (start < end) {
        size_t n = end - start < (off_t)sizeof(zeros) ? (size_t)(end - start) : sizeof(zeros);
        error = write_data(e, out, zeros, n);
        if (error) return error;
        start += n;
    }
    return 0;
}

static size_t sparse_probe(const Entry *e) {
    if (opt.sparse == SPARSE_NEVER) return 0;
    if (opt.sparse == SPARSE_ALWAYS || e->st.st_blocks < (uint64_t)e->st.st_size / 512) return 1024;
    return e->st.st_size >= (off_t)sizeof(zeros) ? sizeof(zeros) : 0;
}

/* With no output descriptor, measure the union of destination blocks touched
 * by data runs. A zero probe may occupy only part of a filesystem block. */
enum { MEASURE_BLOCKS = -1, REPLAY_PREFIX = -2 };
static int copy_stream(Entry *e, int in, int out, bool *skipped, uint64_t unit, uint64_t *blocks) {
    char buffer[32768];
    off_t size = e->st.st_size, written = 0;
    if (size < 0) return EIO;
    /* Probe at the smallest Ext2 block size for known sparse files and
     * --sparse=always. Even dense sources may contain whole zero pages. */
    size_t block = sparse_probe(e);
    bool sparse = block != 0;
    uint64_t counted = 0;
    for (off_t pos = 0; pos < size;) {
        size_t count = size - pos < (off_t)sizeof(buffer) ? (size_t)(size - pos) : sizeof(buffer);
        /* Keep probes aligned even when the source returns short reads. */
        for (size_t used = 0; used < count;) {
            ssize_t n = RETRY(read(in, buffer + used, count - used));
            if (n <= 0) return n ? errno : EAGAIN;
            used += n;
        }
        /* Batch adjacent data blocks. A gap stays pending across buffers
         * as the difference between the next data offset and written. */
        for (size_t i = 0; i < count;) {
            size_t data = i;
            if (!sparse) i = count;
            while (i < count) {
                size_t n = count - i < block ? count - i : block;
                if (!memcmp(buffer + i, zeros, n)) break;
                i += n;
            }
            if (data == i) {
                i += block;
                continue;
            }
            off_t start = pos + (off_t)data;
            if (out == REPLAY_PREFIX) {
                /* Reconstruct the write counter at an interrupted EOF. A
                 * seek creates no bytes until the following write. */
                if ((uint64_t)start >= unit) return EAGAIN;
                ++*blocks;
                written = pos + (off_t)i;
                if ((uint64_t)written >= unit) return 0;
                continue;
            }
            if (out == MEASURE_BLOCKS) {
                uint64_t first = (uint64_t)start / unit;
                uint64_t end = ((uint64_t)pos + i - 1) / unit + 1;
                *blocks += end - (first > counted ? first : counted);
                counted = end;
                continue;
            }
            if (written < start) {
                int error = fill_gap(e, out, written, start, &sparse);
                if (error) return error;
                if (sparse) *skipped = true;
            }
            int error = write_data(e, out, buffer + data, i - data);
            if (error) return error;
            written = pos + (off_t)i;
        }
        pos += count;
    }
    ssize_t extra = RETRY(read(in, buffer, 1));
    if (extra) return extra < 0 ? errno : EAGAIN;
    if (out == REPLAY_PREFIX) {
        if (unit != (uint64_t)size) return EAGAIN;
        if (written != size) ++*blocks; /* trailing ftruncate */
        return 0;
    }
    if (out < 0 || written == size) return 0;
    *skipped = true;
    return fill_gap(e, out, written, size, &sparse);
}

static int record_creation(Entry *e);
static int record_data(Entry *e);

static int copy_bytes(Entry *e) {
    int in = RETRY(open(e->src, O_RDONLY | O_NOFOLLOW));
    if (in < 0) return errno;
    int error = verify(NULL, in, e->original);
    if (error) return finish(in, error);
    int flags = O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW;
    int out;
    if (opt.guarded || opt.journal) {
        Path path;
        strcpy(path, e->tmp);
        parent_path(path);
        int dir = RETRY(open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        if (dir < 0) return finish(in, errno);
        Version now, expected = e->folder.filesystem ? e->folder : e->parent->copy;
        if (RETRY(fversion(dir, &now))) error = errno;
        else if (!identical(now, expected)) error = EAGAIN;
        if (error) return finish(in, finish(dir, error));
        out = RETRY(openat(dir, leaf(e->tmp), flags, 0600));
        error = finish(dir, out < 0 ? errno : 0);
        if (out < 0) return finish(in, error);
    } else out = RETRY(open(e->tmp, flags, 0600));
    if (out < 0) return finish(in, errno);
    struct stat initial;
    if (RETRY(fversion(out, &e->copy)) || RETRY(fstat(out, &initial))) error = errno;
    else if (e->copy.changes || initial.st_size || initial.st_nlink != 1) {
        e->copy = (Version){0};
        error = EAGAIN;
    }
    bool skipped = false;
    if (!error) error = record_creation(e);
    if (!error) error = copy_stream(e, in, out, &skipped, 0, NULL);
    if (!error && (opt.verify || skipped || opt.move || opt.journal || e->is_backup)) {
        error = compare_bytes(in, out, e->st.st_size);
        if (error && opt.verify)
            fprintf(stderr, "%s: data verification failed for '%s': %s\n", opt.name, e->dst,
                    error == EIO ? "content mismatch or I/O error" : strerror(error));
    }
    if (!error) error = verify(NULL, in, e->original);
    error = finish(in, error);
    if (!error && opt.journal) error = record_data(e);
    if (!error) error = finalize(e, out);
    return finish(out, error);
}

/* A merge can publish the first name before staging another name for
 * the same inode. Only reuse the exact version already compared. */
static const char *owner_path(const Entry *owner) {
    return owner->stage_root->publication == PUBLISHED ? owner->dst : owner->tmp;
}

static int stage_shared(Entry *e) {
    Entry *owner = e->shared;
    const char *path = owner_path(owner);
    int error = verify(owner->src, -1, owner->original);
    if (!error) error = verify(path, -1, owner->copy);
    if (error) return error;
    if (RETRY(link(path, e->tmp))) return errno;
    e->owner = owner;
    ++owner->copy.changes;
    int fd = RETRY(open(e->tmp, O_RDONLY | O_NOFOLLOW));
    if (fd < 0) return errno;
    error = verify(NULL, fd, owner->copy);
    if (!error && RETRY(fsync(fd))) error = errno;
    if (!error) error = verify(path, -1, owner->copy);
    return finish(fd, error);
}

static int create(Entry *e, Entry *previous) {
    if (S_ISDIR(e->st.st_mode)) {
        if (RETRY(szpont_stage(e->tmp, NULL, &e->copy))) return errno;
        return opt.journal ? record_creation(e) : 0;
    }
    if (S_ISLNK(e->st.st_mode)) {
        Path linktext;
        unsigned long epoch = szpont_tree_epoch();
        ssize_t n = RETRY(readlink(e->src, linktext, sizeof(linktext)));
        if (n < 0) return errno;
        if (n >= (ssize_t)sizeof(linktext)) return ENAMETOOLONG;
        if (!n || n != e->st.st_size || epoch != szpont_tree_epoch()) return EAGAIN;
        linktext[n] = 0;
        if (RETRY(szpont_stage(e->tmp, linktext, &e->copy))) return errno;
        if (opt.journal) {
            int error = record_creation(e);
            if (error) return error;
        }
        if (opt.verify) {
            Path actual;
            ssize_t got = RETRY(readlink(e->tmp, actual, sizeof(actual)));
            if (got < 0) return errno;
            if (got != n || memcmp(actual, linktext, n)) {
                fprintf(stderr, "%s: symbolic link target mismatch for '%s'\n", opt.name, e->dst);
                return EIO;
            }
        }
        return 0;
    }
    if (e->shared) return stage_shared(e);
    if (e->st.st_nlink > 1) {
        for (Entry *p = previous; p; p = p->previous) {
            if (!identical(p->original, e->original)) continue;
            int error = verify(p->tmp, -1, p->owner->copy);
            if (error) return error;
            if (!RETRY(link(p->tmp, e->tmp))) {
                e->owner = p->owner;
                ++e->owner->copy.changes;
                return verify(e->tmp, -1, e->owner->copy);
            }
            if (errno != ENOTSUP && errno != EPERM && errno != ENOSYS && errno != EMLINK) return errno;
            break;
        }
    }
    return copy_bytes(e);
}

/* Each planned child is checked by name and version at publication.
 * Matching cardinality rules out additional entries without a second index. */
static int check_directory(Entry *e, const char *path, Version expected) {
    int fd = RETRY(open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return errno;
    DIR *dir = fdopendir(fd);
    if (!dir) return finish(fd, errno ? errno : ENOMEM);
    int error = verify(NULL, fd, expected);
    Entry *remaining = e->child;
    while (!error) {
        errno = 0;
        struct dirent *d = readdir(dir);
        if (!d) {
            if (errno == EINTR) continue;
            error = errno ? errno : remaining ? EIO : 0;
            break;
        }
        if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, "..")) continue;
        if (!remaining) { error = EIO; break; }
        remaining = remaining->next;
    }
    if (!error) error = verify(NULL, fd, expected);
    if (closedir(dir) && !error) error = errno;
    if (error) fprintf(stderr, "%s: directory verification failed for '%s'\n", opt.name, path);
    return error;
}

/* Record only names actually created, including a partially written file.
 * The reverse creation chain doubles as a postorder removal plan. */
static int stage(Entry *e, Entry **last) {
    e->owner = e;
    int error = check_source(e);
    if (!error) error = check_route(e);
    if (opt.guarded) {
        for (Entry *p = e->parent; !error && p && !p->dest.filesystem; p = p->parent)
            error = verify(p->tmp, -1, p->copy);
    }
    if (error) return error;
    error = create(e, *last);
    if (e->owner->copy.filesystem) {
        if (*last) ++e->parent->copy.changes;
        e->previous = *last;
        *last = e;
    }
    if (error || !S_ISDIR(e->st.st_mode)) return error;
    for (Entry *c = e->child; c; c = c->next) {
        strcpy(c->tmp, e->tmp);
        error = append(c->tmp, leaf(c->src));
        if (!error) error = verify(e->tmp, -1, e->copy);
        if (!error) error = stage(c, last);
        if (error) {
            if (!opt.failed) opt.failed = c;
            return error;
        }
    }
    if (opt.verify) {
        if (!e->prefix) error = check_directory(e, e->src, e->original);
        if (!error) error = check_directory(e, e->tmp, e->copy);
        if (error) return error;
    }
    int fd = RETRY(open(e->tmp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return errno;
    return finish(fd, finalize(e, fd));
}

static int absent(const char *path) {
    Version now;
    if (!RETRY(szpont_lversion(path, &now))) return EAGAIN;
    return errno == ENOENT ? 0 : errno;
}

static int bound_parent(const char *path, Version expected, Version *now) {
    Path folder;
    strcpy(folder, path);
    parent_path(folder);
    int error = directory_version(folder, now);
    if (error) return error;
    return identical(*now, expected) ? 0 : EAGAIN;
}

static int validate(Entry *last, bool published) {
    for (Entry *e = last; e; e = e->previous) {
        int error = e->removal >= REMOVED ? absent(e->src) : check_source(e);
        if (!error) error = verify(published ? e->dst : e->tmp, -1, e->owner->copy);
        if (!error && e->shared && e->shared->stage_root != e->stage_root) {
            error = verify(e->shared->src, -1, e->shared->original);
            if (!error) error = verify(e->shared->dst, -1, e->shared->copy);
        }
        if (error) return error;
    }
    return 0;
}

/* A staged rename preserves the inode version. A direct move uses copy as
 * its expected post-rename version (including a possible '..' edit). */
static int check_names(Entry *root, Entry *last, bool published) {
    Version now;
    int error = check_route(root);
    if (!error) error = bound_parent(root->dst, root->folder, &now);
    if (!error) error = bound_parent(root->src, root->source_folder, &now);
    if (opt.verify || opt.update || opt.guarded) {
        for (Entry *p = root->parent; !error && p; p = p->parent)
            error = check_source(p);
    }
    if (!error && root->backup) error = verify(root->backup->dst, -1, root->backup->copy);
    if (!error && last) error = validate(last, published);
    if (!error && published) {
        error = absent(last ? root->tmp : root->src);
        if (!error && !last) error = verify(root->dst, -1, root->copy);
    } else if (!error) {
        if (!last) error = verify(root->src, -1, root->original);
        if (!error) error = root->dest.filesystem ? verify(root->dst, -1, root->dest) : absent(root->dst);
    }
    return error;
}

/* Never replay an interrupted mutation. Only a coherent snapshot can prove
 * either that the old names survived or that the rename took effect. */
static int reconcile(Entry *root, Entry *last, int failure) {
    int error = EAGAIN;
    for (int pass = 0; pass < 8; ++pass) {
        unsigned long epoch = szpont_tree_epoch();
        error = check_names(root, last, true);
        bool unchanged = failure && error && !check_names(root, last, false);
        if (epoch != szpont_tree_epoch() || error == EINTR || error == EIO) continue;
        if (!error) {
            root->publication = PUBLISHED;
            if (!last) root->removal = REMOVED;
            return 0;
        }
        if (unchanged) {
            root->publication = UNPUBLISHED;
            return failure;
        }
        break;
    }
    root->publication = AMBIGUOUS;
    return error ? error : EAGAIN;
}

static int erase(Entry *last, Entry *root, bool source) {
    if (source && (root->publication != PUBLISHED || root->durability != DURABLE)) return EIO;
    unsigned long validated = 0;
    for (Entry *e = last; e; e = e->previous) {
        const char *path = source ? e->src : e->tmp;
        Version *v = source ? &e->original : &e->owner->copy;
        Version outer;
        Version *parent = e == root ? &outer : source ? &e->parent->original : &e->parent->copy;
        int error = EAGAIN;
        for (int i = 0; i < 8; ++i) {
            unsigned long epoch = szpont_tree_epoch();
            error = check_route(root);
            if (!error) error = bound_parent(source ? root->src : root->tmp,
                                             source ? root->source_folder : root->folder, &outer);
            /* Only our own unlink may separate two checks of the full tree. */
            if (!error && source && (!validated || epoch != validated)) {
                error = reconcile(root, last, 0);
                if (!error && epoch != szpont_tree_epoch()) {
                    error = EAGAIN;
                    continue;
                }
            }
            if (error) break;
            if (!szpont_publish_tree(path, NULL, v, parent, epoch)) {
                validated = epoch + 1;
                break;
            }
            error = errno;
            if (error == EIO || error == EINTR) {
                Version after;
                unsigned long observed = szpont_tree_epoch();
                if (!bound_parent(path, *parent, &after) && after.changes == parent->changes + 1 &&
                    !absent(path) && observed == szpont_tree_epoch()) {
                    validated = 0;
                    error = 0;
                } else if (source && verify(path, -1, *v)) root->removal = REMOVAL_UNKNOWN;
                break;
            }
            if (error != EAGAIN || !epoch || epoch == szpont_tree_epoch()) break;
        }
        if (error) return error;
        if (source) {
            root->removal = PARTIAL;
            e->removal = REMOVED;
        }
        ++parent->changes;
        if (!source && e != e->owner) ++v->changes;
        if (source && S_ISREG(e->st.st_mode) && e->st.st_nlink > 1)
            for (Entry *p = e->previous; p; p = p->previous)
                if (identical(p->original, *v)) ++p->original.changes;
    }
    return 0;
}

static int confirm(const char *path, bool *accept) {
    *accept = opt.policy != 'n';
    if (opt.policy != 'i' || opt.dry_run) return 0;
    DisplayPath shown;
    fprintf(stderr, "%s: overwrite '%s'? [y/N] ", opt.name, display(shown, path));
    fflush(stderr);
    *accept = false;
    for (bool first = true;; first = false) {
        char ch;
        ssize_t n = RETRY(read(STDIN_FILENO, &ch, 1));
        if (n < 0) return errno;
        if (!n || ch == '\n') return 0;
        if (first) *accept = ch == 'y' || ch == 'Y' || ch == 't' || ch == 'T';
    }
}

/* Tree publication is a no-replace rename. Replacements must instead bind
 * both file versions, including the one seen before the interactive prompt. */
static int check_ancestors(const Entry *root) {
    /* A lexical prefix test misses aliases. Refuse indirect directory
     * moves when a symlink could hide a descendant from the walk. */
    Path path;
    strcpy(path, root->dst);
    for (;;) {
        parent_path(path);
        if (!strcmp(path, "/")) return 0;
        struct stat st;
        if (RETRY(lstat(path, &st))) return errno;
        if (S_ISLNK(st.st_mode)) return ELOOP;
        if (st.st_ino == root->original.inode) {
            Version v;
            if (RETRY(szpont_lversion(path, &v))) return errno;
            if (identical(root->original, v)) return EINVAL;
        }
    }
}

/* A rename of the root does not change when a deeper directory is edited.
 * Check the indexed descendants within the same epoch as publication. */
static int check_descendants(Entry *root, bool fallback) {
    if (fallback && root->child && RETRY(access(root->src, W_OK | X_OK))) return errno;
    for (Entry *c = root->child; c; c = c->next) {
        int error = check_source(c);
        if (!error && fallback && S_ISREG(c->st.st_mode) && RETRY(access(c->src, R_OK))) error = errno;
        if (!error && c->child) error = check_descendants(c, fallback);
        if (error) return error;
    }
    return 0;
}

static int publish(Entry *root, Entry *last, int fd) {
    const char *from = last ? root->tmp : root->src;
    Version *source = last ? &root->owner->copy : &root->original;
    bool sibling = last || identical(root->source_folder, root->folder);
    if (!last) {
        root->copy = root->original;
        if (!sibling && S_ISDIR(root->st.st_mode)) {
            struct statfs fs;
            if (RETRY(fstatfs(fd, &fs))) return errno;
            if (fs.f_type == 0xef53) ++root->copy.changes; /* Ext2 updates '..'. */
        }
    }
    for (int pass = 0; pass < 8; ++pass) {
        unsigned long epoch = szpont_tree_epoch();
        Version now;
        if (RETRY(fversion(fd, &now))) return errno;
        if (!identical(root->folder, now)) return EAGAIN;
        int error = check_names(root, last, false);
        if (!error && !last && S_ISDIR(root->st.st_mode)) error = check_ancestors(root);
        if (!error && !last && opt.guarded) error = check_descendants(root, false);
        if (error) return error;
        if (epoch != szpont_tree_epoch()) continue;
        int rc;
        if (!root->dest.filesystem)
            rc = szpont_publish_tree(from, root->dst, source, &now, epoch);
        else if (last && root->shared)
            /* The staged name intentionally has more than one link. */
            rc = szpont_publish_link(from, root->dst, source, &root->dest, &now, epoch);
        else if (sibling)
            rc = szpont_publish_sibling(from, root->dst, source, &root->dest, &now, epoch);
        else
            rc = szpont_publish_file(from, root->dst, 0, source, &root->dest);
        error = rc ? errno : 0;
        int result = reconcile(root, last, error);
        if (result == EAGAIN && root->publication == UNPUBLISHED && epoch != szpont_tree_epoch()) continue;
        return result;
    }
    return EAGAIN;
}

static int save_backup(Entry *e, int fd);

static int copy_tree(Entry *root, int fd, Entry **last) {
    int error = EEXIST;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        char name[64];
        snprintf(name, sizeof(name), ".szp-%d-%u", (int)getpid(), attempt);
        if (!strcmp(name, leaf(root->dst))) continue;
        if (root->backup && root->backup->tmp[0] && !strcmp(name, leaf(root->backup->tmp))) continue;
        strcpy(root->tmp, root->dst);
        parent_path(root->tmp);
        error = append(root->tmp, name);
        if (!error) error = stage(root, last);
        if (*last || (error != EEXIST && error != ELOOP)) break;
    }
    if (!error && RETRY(fsync(fd))) error = errno;
    if (!error && (opt.verify || opt.update) && root->backup) error = validate(*last, false);
    if (!error && root->backup) error = save_backup(root, fd);
    if (!error) error = publish(root, *last, fd);
    if (error) {
        /* A late I/O error may already have moved the staging name. Only
         * remove matching temporary entries, never the published path. */
        if (*last && (root->publication == AMBIGUOUS || erase(*last, root, false)))
            fprintf(stderr, "%s: check temporary path '%s'\n", opt.name, root->tmp);
        return error;
    }
    return 0;
}

static int sync_parent(const char *path, Version expected) {
    Path folder;
    strcpy(folder, path);
    parent_path(folder);
    int fd = RETRY(open(folder, O_RDONLY | O_DIRECTORY | (opt.journal ? O_NOFOLLOW : 0)));
    if (fd < 0) return errno;
    Version now;
    if (RETRY(fversion(fd, &now))) return finish(fd, errno);
    if (!identical(now, expected)) return finish(fd, EAGAIN);
    return finish(fd, RETRY(fsync(fd)) ? errno : 0);
}

/* Retry only the durability barrier, with fresh descriptors. Never retry
 * close on a possibly recycled descriptor or repeat the rename/backup. */
static int sync_publication(Entry *root, Entry *last) {
    int error = EIO;
    for (int pass = 0; pass < 3; ++pass) {
        error = reconcile(root, last, 0);
        if (error) return error;
        if (root->durability != DURABLE) error = sync_parent(root->dst, root->folder);
        if (!error && root->removal == REMOVED &&
            (last || !identical(root->folder, root->source_folder)))
            error = sync_parent(root->src, root->source_folder);
        int check = reconcile(root, last, 0);
        if (check) return check;
        if (!error) {
            root->durability = DURABLE;
            if (root->removal == REMOVED) root->removal = REMOVAL_SYNCED;
            return 0;
        }
        if (error != EIO && error != EINTR) break;
    }
    return error;
}

/* Publish a private, independent copy with the no-replace tree guard.
 * Keep it on late failures, including a failed parent sync. A rename that
 * falls back to EXDEV must reuse the already published backup. */
static int save_backup(Entry *e, int fd) {
    Entry *b = e->backup, *last = NULL;
    int error = 0;
    if (!b->started) {
        b->started = true;
        error = copy_tree(b, fd, &last);
    } else if (b->publication == PUBLISHED) last = b;
    else error = EAGAIN;
    if (!error) error = sync_publication(b, last);
    if (error) opt.failed = b;
    return error;
}

static int transfer(Entry *e);

/* Merges allow unrelated destination names. Recheck the selected subset
 * after later siblings (including hard links) have been published. */
static int check_merged(Entry *e) {
    if (e->skip) return 0;
    int error = check_source(e);
    if (!error) error = verify(e->dst, -1, e->owner ? e->owner->copy : e->copy);
    if (!error && e->backup) error = verify(e->backup->dst, -1, e->backup->copy);
    if (error) opt.failed = e;
    for (Entry *c = e->child; !error && c; c = c->next) error = check_merged(c);
    return error;
}

static int merge(Entry *e, Version dest) {
    int fd = RETRY(open(e->dst, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return errno;
    int error = verify(NULL, fd, dest);
    if (!error && opt.verify && !e->prefix) error = check_directory(e, e->src, e->original);
    for (Entry *child = e->child; !error && child; child = child->next)
        error = transfer(child);
    if (!error) error = check_source(e);
    if (!error) error = check_route(e);
    if (!error && (opt.preserve || opt.verify || opt.guarded)) {
        if (RETRY(fversion(fd, &e->copy))) error = errno;
        else if (!identical(e->copy, dest)) error = EAGAIN;
        else error = verify(e->dst, -1, e->copy);
    }
    if (!error && opt.preserve && !e->prefix) error = finalize(e, fd);
    else if (!error && RETRY(fsync(fd))) error = errno;
    if (!error && opt.verify && !e->parent) {
        for (int pass = 0; pass < 8; ++pass) {
            unsigned long epoch = szpont_tree_epoch();
            error = check_merged(e);
            if (error || epoch == szpont_tree_epoch()) break;
            error = EAGAIN;
        }
    }
    return finish(fd, error);
}

static int recheck(Entry *e) {
    int error = check_route(e);
    if (!error) error = check_source(e);
    if (error || !e->folder.filesystem) return error;
    Path folder;
    strcpy(folder, e->dst);
    parent_path(folder);
    Version now;
    error = bound_parent(e->src, e->source_folder, &now);
    if (error) return error;
    error = directory_version(folder, &now);
    if (error) return error;
    /* Earlier siblings may legitimately have changed the directory counter. */
    if (!identical(e->folder, now)) return EAGAIN;
    if (e->dest.filesystem) return verify(e->dst, -1, e->dest);
    if (!RETRY(szpont_lversion(e->dst, &now))) return EAGAIN;
    return errno == ENOENT ? 0 : errno;
}

static int capacity(Operation *plan, int count, Entry *fallback);
static int journal_move(Entry *root);

static bool merging(const Entry *e) {
    return e->dest.filesystem && S_ISDIR(e->st.st_mode) &&
           (!opt.move || e->folder.filesystem != e->original.filesystem);
}

static int close_publication(Entry *e, Entry *last, int fd, int error) {
    error = finish(fd, error);
    if (e->publication != PUBLISHED) return error;
    /* A late close error requires the same fresh, checked barrier. */
    return sync_publication(e, last);
}

static int execute_entry(Entry *e) {
    int error = recheck(e);
    if (error) return error;
    Path folder;
    strcpy(folder, e->dst);
    parent_path(folder);
    int fd = RETRY(open(folder, O_RDONLY | O_DIRECTORY));
    if (fd < 0) return errno;
    Version parent;
    if (RETRY(fversion(fd, &parent))) return finish(fd, errno);
    if (!identical(parent, e->folder)) return finish(fd, EAGAIN);
    if (opt.move && parent.filesystem == e->original.filesystem) {
        if (e->backup && (error = save_backup(e, fd))) return finish(fd, error);
        error = publish(e, NULL, fd);
        if (error != EXDEV || e->publication != UNPUBLISHED) return close_publication(e, NULL, fd, error);
        /* A driver may still decline a same-volume rename. */
        e->copy = (Version){0};
        /* The fallback needs write access inside the tree, unlike rename. */
        error = opt.guarded ? check_descendants(e, true) : snapshot(e, e->dest, parent, false);
        if (!error) error = capacity(NULL, 0, e);
    }
    if (!error && opt.move) {
        error = finish(fd, 0);
        return error ? error : journal_move(e);
    }
    if (!error && S_ISDIR(e->st.st_mode) && e->dest.filesystem) {
        error = finish(fd, merge(e, e->dest));
        if (!error) e->durability = DURABLE;
        return error;
    }
    Entry *last = NULL;
    if (!error) error = copy_tree(e, fd, &last);
    error = close_publication(e, last, fd, error);
    return error;
}

static int transfer(Entry *e) {
    /* Replacing a name drops one link from the old inode. Carry only our
     * confirmed changes through the chain, including across skipped names. */
    if (e->previous_alias) {
        Entry *prev = e->previous_alias;
        e->dest.changes = prev->dest.changes + (prev->publication == PUBLISHED);
        if (e->backup) e->backup->original.changes = e->dest.changes;
    }
    if (e->skip) return 0;
    e->started = true;
    int error = execute_entry(e);
    if (error && !opt.failed) opt.failed = e;
    return error;
}

/* Resolve aliases in ancestors only: the final component may itself be a
 * dangling symlink, or a name which does not exist yet. */
static int resolve_parent(Path result, const char *path) {
    if (!strcmp(path, "/")) { strcpy(result, path); return 0; }
    Path folder;
    strcpy(folder, path);
    parent_path(folder);
    char *resolved = realpath(folder, NULL);
    if (!resolved) return errno;
    int error = absolute(result, resolved);
    free(resolved);
    return error ? error : append(result, leaf(path));
}

static int operand(Operation *op, const char *arg, const char *target, bool into, Version base) {
    Entry *root = &op->root;
    strcpy(root->dst, target);
    if (opt.parents) {
        int error = components(root->dst, arg, true);
        if (error) return error;
        if (!strcmp(root->dst, target)) return EINVAL;
    }
    int error = absolute(root->src, arg);
    if (error) return error;
    if (!strcmp(root->src, "/")) return EINVAL;
    if (opt.guarded) {
        Path folder;
        strcpy(folder, root->src);
        parent_path(folder);
        error = plain_directories(folder);
        if (error) return error;
    }
    error = inspect(root);
    if (error) return error;
    if (arg[strlen(arg) - 1] == '/' && !S_ISDIR(root->st.st_mode)) return ENOTDIR;
    if (S_ISDIR(root->st.st_mode) && !opt.recursive) return EISDIR;
    if (opt.parents) {
        /* Missing ancestors cannot be realpath'd. Both walks disallow
         * symlink ancestors, so the normalized names are unambiguous. */
        strcpy(op->source, root->src);
        strcpy(op->target, root->dst);
        return 0;
    }
    size_t len = strlen(arg);
    while (len && arg[len - 1] == '/') --len;
    size_t start = len;
    while (start && arg[start - 1] != '/') --start;
    bool dot = (len - start == 1 && arg[start] == '.') || (len - start == 2 && !strncmp(arg + start, "..", 2));
    if (dot && opt.move) return EINVAL;
    if (into && !dot) error = append(root->dst, leaf(root->src));
    if (!error) error = resolve_parent(op->source, root->src);
    if (!error) error = resolve_parent(op->target, root->dst);
    if (error) return error;
    if (into && !dot) root->folder = base;
    else {
        Path folder;
        strcpy(folder, root->dst);
        parent_path(folder);
        error = directory_version(folder, &root->folder);
    }
    return error;
}

static bool contains(const char *a, const char *b) {
    size_t n = strlen(a);
    return !strncmp(a, b, n) && (n == 1 || !b[n] || b[n] == '/');
}

static bool overlaps(const char *a, const char *b) {
    return contains(a, b) || contains(b, a);
}

static int conflict(const char *a, const char *b) {
    DisplayPath first, second;
    fprintf(stderr, "%s: conflicting paths '%s' and '%s'\n", opt.name, display(first, a), display(second, b));
    return EINVAL;
}

static int protect_path(const Entry *e, const char *path) {
    if (!*path) return 0;
    if (overlaps(e->src, path)) return conflict(e->src, path);
    if (overlaps(e->dst, path)) return conflict(e->dst, path);
    return 0;
}

/* After checking complete operand paths, fold their common prefixes into
 * ordinary merge/staging nodes. Never enumerate an implicit source folder. */
static int group_parents(Operation **plan, int *count) {
    Operation *groups = calloc(*count, sizeof(*groups));
    if (!groups) return ENOMEM;
    int used = 0, error = 0;
    size_t base = strlen(opt.base_path);
    for (int i = 0; !error && i < *count; ++i) {
        if ((*plan)[i].invalid) continue;
        Entry *input = &(*plan)[i].root, *parent = NULL;
        opt.failed = input;
        const char *part = input->dst + base + (base > 1);
        for (;;) {
            const char *end = strchr(part, '/');
            size_t suffix = end ? strlen(end) : 0;
            Path dst, src;
            strcpy(dst, input->dst);
            strcpy(src, input->src);
            dst[strlen(dst) - suffix] = 0;
            src[strlen(src) - suffix] = 0;
            Entry *node;
            if (!parent) {
                int j = 0;
                while (j < used && strcmp(groups[j].root.dst, dst)) ++j;
                if (j == used) ++used;
                node = &groups[j].root;
            } else {
                Entry **slot = &parent->child;
                while (*slot && strcmp((*slot)->dst, dst)) slot = &(*slot)->next;
                if (!*slot) *slot = calloc(1, sizeof(**slot));
                node = *slot;
                if (!node) { error = ENOMEM; break; }
            }
            if (node->dst[0]) {
                if (!end || !node->prefix || strcmp(node->src, src)) {
                    error = conflict(node->src, src);
                    break;
                }
            } else {
                if (!end) *node = *input;
                else {
                    node->prefix = true;
                    strcpy(node->src, src);
                    strcpy(node->dst, dst);
                    error = inspect(node);
                    if (!error && !S_ISDIR(node->st.st_mode)) error = ENOTDIR;
                    if (error) break;
                }
                node->parent = parent;
                if (!parent) node->folder = opt.base;
            }
            if (!end) break;
            parent = node;
            part = end + 1;
        }
    }
    if (error) {
        for (int j = 0; j < used; ++j) release(groups[j].root.child);
        free(groups);
        return error;
    }
    opt.failed = NULL;
    free(*plan);
    *plan = groups;
    *count = used;
    return 0;
}

static int check_paths(Operation *plan, int i) {
    Operation *a = &plan[i];
    for (int j = 0; j <= i; ++j) {
        Operation *b = &plan[j];
        if (b->invalid) continue;
        if (i != j) {
            if (overlaps(a->target, b->target) || overlaps(a->root.dst, b->root.dst))
                return conflict(a->root.dst, b->root.dst);
            if (identical(a->root.original, b->root.original) || overlaps(a->source, b->source) ||
                overlaps(a->root.src, b->root.src)) return conflict(a->root.src, b->root.src);
        }
        if (overlaps(a->source, b->target) || overlaps(a->root.src, b->root.dst))
            return conflict(a->root.src, b->root.dst);
        if (overlaps(b->source, a->target) || overlaps(b->root.src, a->root.dst))
            return conflict(b->root.src, a->root.dst);
    }
    return 0;
}

/* Paths alone cannot detect a hard link in a directory being merged.
 * Multiple links within one input tree are intentional and staged together. */
enum { BUCKETS = 1024 };
static int bind_name(Binding **index, Binding *item, Version *v, const char *path, const Entry *tree,
                     Entry *output) {
    Binding **head = &index[(v->filesystem ^ v->inode) % BUCKETS];
    for (Binding *b = *head; b; b = b->next) {
        if (!identical(*b->version, *v)) continue;
        if (tree && tree == b->source_tree) return 0;
        /* A previous recursive copy may have preserved hard links. Plan
         * each destination name independently, in publication order. */
        if (output && b->last_output) {
            if (b->version->changes != v->changes) return EAGAIN;
            output->previous_alias = b->last_output;
            b->last_output = output;
            return 0;
        }
        return conflict(path, b->path);
    }
    *item = (Binding){v, path, tree, *head, output};
    *head = item;
    return 0;
}

/* Only children of an existing merge directory have separate publication
 * points. A new subtree is covered by its root's no-replace guard. */
static int prepare(Entry *e, Entry *tree, Binding **index) {
    int error = check_route(e);
    if (!error && !e->prefix) error = bind_name(index, &e->input, &e->original, e->src, tree, NULL);
    if (error) return error;
    bool directory = S_ISDIR(e->st.st_mode);
    if (e->folder.filesystem) {
        if (e->parent) e->source_folder = e->parent->original;
        else {
            Path folder;
            strcpy(folder, e->src);
            parent_path(folder);
            error = directory_version(folder, &e->source_folder);
            if (error) return error;
        }
        if (RETRY(szpont_lversion(e->dst, &e->dest))) {
            if (errno != ENOENT) return errno;
            e->dest = (Version){0};
        } else {
            struct stat st;
            if (RETRY(lstat(e->dst, &st))) return errno;
            if ((opt.update || opt.guarded) && st.st_ino != e->dest.inode) return EAGAIN;
            if (opt.guarded && directory && S_ISLNK(st.st_mode)) return ELOOP;
            e->dest_mode = st.st_mode;
            if (S_ISREG(st.st_mode) && st.st_nlink == 1 && e->dest.filesystem == e->folder.filesystem) {
                e->reclaim_inode = true;
                e->reclaim_blocks = st.st_blocks;
            }
            if (directory != S_ISDIR(st.st_mode)) return directory ? ENOTDIR : EISDIR;
            /* Compare only regular files. Directory mtimes say nothing about
             * their children, and symlinks retain the no-follow policy. */
            bool update_file = opt.update && S_ISREG(st.st_mode) && S_ISREG(e->st.st_mode);
            if (update_file) {
                struct timespec src = e->st.st_mtim, dst = st.st_mtim;
                e->up_to_date = dst.tv_sec > src.tv_sec ||
                                (dst.tv_sec == src.tv_sec && dst.tv_nsec >= src.tv_nsec);
            }
            error = bind_name(index, &e->output, &e->dest, e->dst, NULL,
                              update_file && st.st_nlink > 1 ? e : NULL);
            if (error) return error;
        }
        error = recheck(e);
        if (error) return error;
    }
    if (!e->prefix && (!e->parent || e->parent->prefix) && directory) {
        bool rename = opt.move && e->folder.filesystem == e->original.filesystem;
        if (rename) {
            if (e->dest.filesystem) return 0;
            error = check_ancestors(e);
            /* A direct rename also moves every nested name, including a
             * redirected list or a hard link to another selected source. */
            if (error || !opt.guarded) return error;
        }
        error = snapshot(e, e->dest, e->folder, rename);
        if (error) return error;
    }
    for (Entry *c = e->child; c; c = c->next) {
        c->folder = e->dest;
        error = prepare(c, e->prefix ? c : tree, index);
        if (error) {
            if (!opt.failed) opt.failed = c;
            return error;
        }
    }
    return 0;
}

/* A currently absent name may be the destination of a later operand or
 * merge child. Match by parent identity so aliases cannot hide it. */
static bool reserved(const Entry *other, Version folder, const char *name) {
    return identical(other->folder, folder) &&
           (!strcmp(leaf(other->dst), name) ||
            (other->backup && other->backup->dst[0] && !strcmp(leaf(other->backup->dst), name)));
}

static int plan_backup(Entry *e, Operation *plan, int count) {
    Entry *b = calloc(1, sizeof(*b));
    if (!b) return ENOMEM;
    e->backup = b;
    b->is_backup = true;
    if (opt.guarded) b->parent = e->parent;
    b->source_folder = b->folder = e->folder;
    b->original = e->dest;
    strcpy(b->src, e->dst);
    if (RETRY(lstat(b->src, &b->st))) return errno;
    if (!S_ISREG(b->st.st_mode) || b->st.st_ino != b->original.inode) return EAGAIN;
    if (RETRY(access(b->src, R_OK))) return errno;

    for (unsigned n = opt.numbered ? 1 : 0;; ++n) {
        char name[128];
        int len = n ? snprintf(name, sizeof(name), "%s.~%u~", leaf(e->dst), n)
                    : snprintf(name, sizeof(name), "%s~", leaf(e->dst));
        if (len < 0 || (size_t)len >= sizeof(name)) return ENAMETOOLONG;
        strcpy(b->dst, e->dst);
        parent_path(b->dst);
        int error = append(b->dst, name);
        if (error) return error;
        Version occupied;
        if (RETRY(szpont_lversion(b->dst, &occupied))) {
            if (errno != ENOENT) return errno;
            bool taken = false;
            if (e->parent) {
                for (Entry *c = e->parent->child; c && !taken; c = c->next)
                    if (c != e) taken = reserved(c, b->folder, name);
            } else {
                for (int i = 0; i < count && !taken; ++i)
                    if (&plan[i].root != e) taken = reserved(&plan[i].root, b->folder, name);
            }
            if (!taken) return 0;
        }
        if (n == (unsigned)-1) return EEXIST;
    }
}

static int approve(Entry *e, Operation *plan, int count) {
    opt.failed = e;
    if (e->up_to_date) { e->skip = true; return 0; }
    bool merge_dir = merging(e);
    if (e->dest.filesystem && !merge_dir) {
        bool accept;
        int error = confirm(e->dst, &accept);
        if (error) return error;
        if (!accept) { e->skip = true; return 0; }
        if (S_ISDIR(e->st.st_mode)) return EEXIST;
        if (!S_ISREG(e->dest_mode) || !S_ISREG(e->st.st_mode)) return ENOTSUP;
        if (opt.backup) {
            error = plan_backup(e, plan, count);
            if (error) return error;
        }
    }
    Path folder;
    if (opt.move) {
        strcpy(folder, e->src);
        parent_path(folder);
        if (RETRY(access(folder, W_OK | X_OK))) return errno;
    }
    if (!merge_dir) {
        strcpy(folder, e->dst);
        parent_path(folder);
        return RETRY(access(folder, W_OK | X_OK)) ? errno : 0;
    }
    for (Entry *c = e->child; c; c = c->next) {
        int error = approve(c, plan, count);
        if (error) return error;
    }
    return 0;
}

static int validate_plan(Entry *e) {
    if (e->skip && !e->up_to_date) return 0;
    opt.failed = e;
    int error = recheck(e);
    if (e->skip) return error;
    if (!error && e->backup) {
        opt.failed = e->backup;
        error = recheck(e->backup);
        if (error) return error;
        opt.failed = e;
    }
    if (!error && opt.move && opt.guarded && e->folder.filesystem == e->original.filesystem)
        return check_descendants(e, false);
    if (!error && S_ISREG(e->st.st_mode) && (!opt.move || e->folder.filesystem != e->original.filesystem)
        && RETRY(access(e->src, R_OK))) return errno;
    for (Entry *c = e->child; !error && c; c = c->next) error = validate_plan(c);
    return error;
}

typedef struct Volume Volume;
struct Volume {
    Version folder;
    Path path;
    struct statvfs stats;
    bool dense, copy_links;
    uint64_t unit, logical;
    Entry *first, *last;
    Volume *next;
};

static uint64_t add_size(uint64_t a, uint64_t b) {
    return b > UINT64_MAX - a ? UINT64_MAX : a + b;
}

static uint64_t bytes(uint64_t blocks, uint64_t unit) {
    return blocks > UINT64_MAX / unit ? UINT64_MAX : blocks * unit;
}

static uint64_t rounded(uint64_t n, uint64_t unit) {
    return bytes(n / unit + (n % unit != 0), unit);
}

/* The version filesystem identifies the live mount, even for aliases and
 * filesystems with a zero or cloned on-disk UUID. Probe one bound fd per pool. */
static int volume_for(Volume **list, Version folder, const char *path, Volume **result) {
    for (Volume *v = *list; v; v = v->next) {
        if (v->folder.filesystem == folder.filesystem) { *result = v; return 0; }
    }
    int fd = RETRY(open(path, O_RDONLY | O_DIRECTORY));
    if (fd < 0) return errno;
    Version now;
    if (RETRY(fversion(fd, &now))) return finish(fd, errno);
    if (!identical(now, folder)) return finish(fd, EAGAIN);
    Volume *v = calloc(1, sizeof(*v));
    if (!v) return finish(fd, ENOMEM);
    v->folder = folder;
    strcpy(v->path, path);
    v->next = *list;
    *result = *list = v;
    if (RETRY(fstatvfs(fd, &v->stats))) {
        if (errno != ENOSYS && errno != ENOTSUP) return finish(fd, errno);
        v->stats = (struct statvfs){0};
    }
    v->unit = v->stats.f_frsize ? v->stats.f_frsize : v->stats.f_bsize;
    if (!v->unit) { v->stats.f_blocks = 0; v->unit = 1; }
    /* Native tmpfs charges all pages through EOF, even after ftruncate. */
    struct statfs fs;
    if (!RETRY(fstatfs(fd, &fs))) {
        v->dense = fs.f_type == 0x01021994;
        v->copy_links = fs.f_type == 0x858458f6; /* initramfs emulates link by copying */
    }
    return finish(fd, 0);
}

/* Verified copies and updates share selected links across merge children.
 * Keep backups independent and charge each shared inode only once. */
static int queue_space(Volume *v, Entry *e, Entry *root, Entry **links) {
    if (opt.dry_run && e != root && e->parent && e->parent->prefix)
        printf("%s: %s '%s' -> '%s' (volume %lu)\n", opt.name, e->prefix ? "mkdir" : "copy",
               e->src, e->dst, (unsigned long)v->folder.filesystem);
    if (S_ISREG(e->st.st_mode) && root) {
        if (e->st.st_size < 0) { opt.failed = e; return EIO; }
        if (e->st.st_nlink > 1) {
            Entry **head = &links[e->original.inode % BUCKETS];
            for (Entry *p = *head; p; p = p->link_next) {
                if (!identical(p->original, e->original)) continue;
                if (opt.journal && v->copy_links) {
                    if (opt.verify && !e->is_backup && !p->is_backup) { opt.failed = e; return ENOTSUP; }
                    continue;
                }
                if ((opt.verify || opt.update) && !e->is_backup && !p->is_backup) {
                    if (p->stage_root->folder.filesystem != root->folder.filesystem) {
                        if (!opt.verify) continue;
                        opt.failed = e;
                        return EXDEV;
                    }
                    e->shared = p;
                    e->stage_root = root;
                    return 0;
                }
                if (p->stage_root == root) {
                    if (opt.journal) { e->shared = p; e->stage_root = root; }
                    return 0;
                }
            }
            e->link_next = *head;
            *head = e;
        }
        v->logical = add_size(v->logical, rounded(e->st.st_size, v->unit));
    }
    e->stage_root = root; /* NULL denotes a direct rename. */
    e->space_next = NULL;
    if (v->last) v->last->space_next = e;
    else v->first = e;
    v->last = e;
    for (Entry *c = e->child; root && c; c = c->next) {
        int error = queue_space(v, c, root, links);
        if (error) return error;
    }
    return 0;
}

static int plan_space(Volume **list, Entry *e, Entry **links, bool fallback) {
    opt.failed = e;
    bool merge_dir = merging(e);
    bool rename = opt.move && !fallback && e->folder.filesystem == e->original.filesystem;
    Path path;
    strcpy(path, e->dst);
    if (!merge_dir) parent_path(path);
    Volume *v = NULL;
    int error = volume_for(list, merge_dir ? e->dest : e->folder, path, &v);
    if (error) return error;
    if (opt.dry_run) {
        DisplayPath src, dst, backup;
        const char *action = e->skip ? "skip" : merge_dir ? "merge" : rename ? "rename" :
                             opt.move ? "copy then remove" : e->prefix ? "mkdir" : "copy";
        printf("%s: %s '%s' -> '%s' (volume %lu)%s\n", opt.name, action, display(src, e->src), display(dst, e->dst),
               (unsigned long)v->folder.filesystem, !e->dest.filesystem || merge_dir ? "" :
               e->up_to_date ? " [destination newer or same age]" : e->skip ? " [exists]" :
               opt.policy == 'i' ? " [overwrite if confirmed]" : " [replace]");
        if (e->backup) printf("  backup '%s' -> '%s'\n", display(dst, e->dst), display(backup, e->backup->dst));
        if (opt.verify && !e->skip) {
            const char *scope = merge_dir ? "selected merge entries" :
                S_ISDIR(e->st.st_mode) ? "complete tree, all file bytes, symlink targets and hardlink identities" :
                S_ISLNK(e->st.st_mode) ? "symlink target" : "all file bytes and hardlink identity";
            printf("  verify %s%s; sync and recheck source and destination versions\n",
                   scope, e->backup ? " and backup bytes" : "");
        }
    }
    if (e->skip) return 0;
    if (merge_dir) {
        for (Entry *c = e->child; c; c = c->next) {
            error = plan_space(list, c, links, false);
            if (error) return error;
        }
        return 0;
    }
    if (e->backup && e->backup->publication == UNPUBLISHED) {
        error = queue_space(v, e->backup, e->backup, links);
        if (error) return error;
    }
    return queue_space(v, e, rename ? NULL : e, links);
}

static int measure_file(Volume *v, Entry *e, bool probe, uint64_t *minimum, uint64_t *estimate) {
    uint64_t size = rounded(e->st.st_size, v->unit);
    if (v->dense || !sparse_probe(e)) {
        *minimum = *estimate = size;
        return 0;
    }
    uint64_t allocated = rounded(bytes(e->st.st_blocks, 512), v->unit);
    *estimate = allocated < size ? allocated : size;
    if (!probe || !allocated) return 0;
    int fd = RETRY(open(e->src, O_RDONLY | O_NOFOLLOW));
    if (fd < 0) return errno;
    uint64_t blocks = 0;
    int error = verify(NULL, fd, e->original);
    if (!error) error = copy_stream(e, fd, MEASURE_BLOCKS, NULL, v->unit, &blocks);
    if (!error) error = verify(NULL, fd, e->original);
    *minimum = *estimate = bytes(blocks, v->unit);
    return finish(fd, error);
}

static void update_peak(uint64_t *peak, uint64_t total, uint64_t released) {
    if (total > released && total - released > *peak) *peak = total - released;
}

static int check_volume(Volume *v) {
    struct statvfs *s = &v->stats;
    uint64_t available = bytes(s->f_bavail, v->unit), free_bytes = bytes(s->f_bfree, v->unit);
    bool probe = (s->f_blocks && v->logical > available) || (opt.dry_run && opt.sparse == SPARSE_ALWAYS);
    TransferPeak total = {0}, peak = {0};
    uint64_t released = 0, removed = 0;
    for (Entry *e = v->first; e; e = e->space_next) {
        if (e->stage_root) {
            uint64_t minimum = 0, estimate = v->dense && S_ISDIR(e->st.st_mode) ? 0 : v->unit;
            if (S_ISREG(e->st.st_mode)) {
                int error = measure_file(v, e, probe, &minimum, &estimate);
                if (error) { opt.failed = e; return error; }
            }
            total.minimum_bytes = add_size(total.minimum_bytes, minimum);
            total.estimated_bytes = add_size(total.estimated_bytes, estimate);
            ++total.inodes;
            update_peak(&peak.minimum_bytes, total.minimum_bytes, released);
            update_peak(&peak.estimated_bytes, total.estimated_bytes, released);
            update_peak(&peak.inodes, total.inodes, removed);
        }
        /* Old bytes are already absent from bavail. Credit a last link only
         * AFTER the temporary file and its backup coexist with the old name.
         * Open descriptors can delay reclamation, so this is optimistic. */
        if (e->reclaim_inode) {
            released = add_size(released, bytes(e->reclaim_blocks, 512));
            ++removed;
        }
    }
    /* Reserve eligibility depends on mount-specific uid/gid settings. */
    bool shortage = (s->f_blocks && peak.minimum_bytes > free_bytes) ||
                    (s->f_files && peak.inodes > s->f_ffree);
    bool risk = s->f_blocks && peak.estimated_bytes > available;
    if (opt.dry_run || shortage || risk) {
        FILE *out = opt.dry_run ? stdout : stderr;
        DisplayPath shown;
        fprintf(out, "%s: volume %lu '%s': minimum %lu bytes, estimated peak %lu bytes, available ",
                opt.name, (unsigned long)v->folder.filesystem, display(shown, v->path), peak.minimum_bytes, peak.estimated_bytes);
        if (s->f_blocks) fprintf(out, "%lu bytes", available);
        else fprintf(out, "unknown");
        fprintf(out, "; inodes %lu, available ", peak.inodes);
        if (s->f_files) fprintf(out, "%lu", s->f_favail);
        else fprintf(out, "unknown");
        fprintf(out, "%s\n", shortage ? "; no space left on device" : risk ? "; warning: estimated shortage" : "");
    }
    return shortage ? ENOSPC : 0;
}

static int capacity(Operation *plan, int count, Entry *fallback) {
    Volume *list = NULL;
    Entry *links[BUCKETS] = {0};
    int error = 0;
    if (fallback) error = plan_space(&list, fallback, links, true);
    for (int i = 0; !error && i < count; ++i)
        if (!plan[i].invalid) error = plan_space(&list, &plan[i].root, links, false);
    if (!error) {
        for (Volume *v = list; v; v = v->next) {
            int rc = check_volume(v);
            if (rc == ENOSPC && !error) { opt.failed = v->first; error = rc; }
            if (rc && rc != ENOSPC) { error = rc; break; }
        }
    }
    while (list) {
        Volume *next = list->next;
        free(list);
        list = next;
    }
    if (!error) opt.failed = NULL;
    return error;
}

static const char *reason(int error) {
    switch (error) {
    case EAGAIN: return "file or directory changed during transfer";
    case ELOOP: return "unsafe symbolic link in path";
    case ENAMETOOLONG: return "path or name too long";
    case ENOTSUP: return "unsupported file type or replacement";
    case EINVAL: return "same file, descendant or invalid path";
    case ENOSPC: return "no space left on device";
    case EACCES: return "permission denied";
    default: return strerror(error);
    }
}

#include "transfer_recovery.h"
#include "copy_recovery.h"

static void report(const Entry *e) {
    DisplayPath src, dst;
    if (e->backup && e->backup->started) {
        const Entry *b = e->backup;
        const char *status = b->publication == AMBIGUOUS ? "publication uncertain" :
                             b->publication == UNPUBLISHED ? "not published" :
                             b->durability == DURABLE ? "saved" : "published; durability not confirmed";
        fprintf(stderr, "%s: backup '%s': %s\n", opt.name, display(dst, b->dst), status);
    }
    const char *state;
    if (e->skip) state = "skipped";
    else if (!e->started) state = "not started";
    else if (merging(e)) {
        for (const Entry *c = e->child; c; c = c->next) report(c);
        state = e->durability == DURABLE ? "merge completed" : "merge incomplete";
        if (opt.move && e->removal == REMOVAL_SYNCED) state = "merged; source removed";
        else if (opt.move && e->removal == REMOVAL_UNKNOWN) state = "merged; source removal uncertain";
    }
    else if (e->publication == AMBIGUOUS) {
        if (e->removal == PARTIAL) state = "publication uncertain; source partly removed";
        else if (e->removal == REMOVED) state = "publication uncertain; source removed";
        else state = "publication uncertain; check both paths";
    }
    else if (e->publication == PUBLISHED) {
        if (e->removal == REMOVAL_SYNCED) state = "moved";
        else if (e->removal == REMOVED) state = "moved; durability not confirmed";
        else if (e->removal == PARTIAL) state = "published; source partly removed";
        else if (e->removal == REMOVAL_UNKNOWN) state = "published; source removal uncertain";
        else if (e->durability != DURABLE) state = opt.move ? "published; durability not confirmed; source retained" :
                                                            "published; durability not confirmed";
        else state = opt.move ? "published; source removal not completed" : "copied";
    }
    else state = "not published";
    fprintf(stderr, "%s: '%s' -> '%s': %s\n", opt.name, display(src, e->src), display(dst, e->dst), state);
}

/* A list names entries below the working directory, never the working
 * directory itself. Allow find's leading ./ but reject a final dot, which
 * otherwise has special merge-into-destination semantics in operand(). */
static int list_path(const char *path) {
    if (*path == '/') return EINVAL;
    Path normalized = "/";
    int error = components(normalized, path, true);
    if (error) return error;
    size_t n = strlen(path);
    while (n && path[n - 1] == '/') --n;
    if (!n || (path[n - 1] == '.' && (n == 1 || path[n - 2] == '/'))) return EINVAL;
    return 0;
}

static int read_list(TransferList *list, const char *file, int *count, Version *manifest) {
    bool stream = !strcmp(file, "-");
    if (strlen(file) >= sizeof(Path)) {
        fprintf(stderr, "%s: file list path too long; nothing changed\n", opt.name);
        return 1;
    }
    int fd = stream ? STDIN_FILENO : RETRY(open(file, O_RDONLY | (opt.move || opt.journal ? O_NOFOLLOW | O_NONBLOCK : 0)));
    int error = fd < 0 ? errno : 0;
    if (!error && (opt.move || opt.journal)) {
        struct stat st;
        if (RETRY(fstat(fd, &st))) error = errno;
        else if (S_ISREG(st.st_mode)) {
            if (RETRY(fversion(fd, manifest))) error = errno;
        } else if (!stream || S_ISDIR(st.st_mode)) error = EINVAL;
    }
    const char *problem = NULL;
    size_t start = 0, used = 0;
    *count = 0;
    while (!error && !problem) {
        char buf[4096];
        ssize_t n = RETRY(read(fd, buf, sizeof(buf)));
        if (n < 0) { error = errno; break; }
        if (!n) {
            if (used != start) problem = "missing terminating NUL";
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (*count == TRANSFER_LIST_RECORDS) { problem = "record limit exceeded"; break; }
            if (used == sizeof(list->data)) { problem = "byte limit exceeded"; break; }
            if (used - start >= sizeof(Path) - 1 && buf[i]) { error = ENAMETOOLONG; break; }
            list->data[used++] = buf[i];
            if (buf[i]) continue;
            char *path = list->data + start;
            if (!*path) { problem = "empty path"; break; }
            error = list_path(path);
            if (error == EINVAL) problem = "expected a relative entry without '..' or a final '.'";
            if (error) break;
            list->paths[(*count)++] = path;
            start = used;
        }
    }
    if (!problem && !error && manifest->filesystem) error = verify(NULL, fd, *manifest);
    if (!stream && fd >= 0) error = finish(fd, error);
    if (!problem && !error) return 0;
    fprintf(stderr, "%s: file list '%s', record %d: %s; nothing changed\n",
            opt.name, file, *count + 1, problem ? problem : reason(error));
    return 1;
}

static int run_transfer(int argc, char **argv, bool move, TransferList *list) {
    const char *list_file = NULL;
    opt.policy = 0;
    opt.journal = false;
    opt.sparse = SPARSE_AUTO;
    opt.backup = opt.numbered = opt.dry_run = opt.verify = opt.update = opt.parents = false;
    opt.failed = NULL;
    opt.name = move ? "mv" : "cp";
    opt.move = opt.recursive = opt.preserve = move;
    int first = 1;
    for (; first < argc && argv[first][0] == '-' && argv[first][1]; ++first) {
        if (!strcmp(argv[first], "--")) { ++first; break; }
        if (!strncmp(argv[first], "--files0-from=", 14)) {
            if (list_file || !argv[first][14]) goto usage;
            list_file = argv[first] + 14;
            continue;
        }
        if (!strcmp(argv[first], "--dry-run")) { opt.dry_run = true; continue; }
        if (!move && !strcmp(argv[first], "--journal")) { opt.journal = true; continue; }
        if (!move && !strcmp(argv[first], "--verify")) { opt.verify = true; continue; }
        if (!move && !strcmp(argv[first], "--parents")) { opt.parents = true; continue; }
        if (!move && !strcmp(argv[first], "--update")) { opt.update = true; continue; }
        if (!move && !strncmp(argv[first], "--sparse=", 9)) {
            const char *mode = argv[first] + 9;
            if (!strcmp(mode, "auto")) opt.sparse = SPARSE_AUTO;
            else if (!strcmp(mode, "always")) opt.sparse = SPARSE_ALWAYS;
            else if (!strcmp(mode, "never")) opt.sparse = SPARSE_NEVER;
            else goto usage;
            continue;
        }
        if (!strcmp(argv[first], "--backup=numbered")) {
            opt.backup = opt.numbered = true;
            continue;
        }
        for (const char *p = argv[first] + 1; *p; ++p) {
            switch (*p) {
            case 'R': case 'r': opt.recursive = true; break;
            case 'p': opt.preserve = true; break;
            case 'u':
                if (move) goto usage;
                opt.update = true;
                break;
            case 'b': opt.backup = true; break;
            case 'i': case 'f': case 'n': opt.policy = *p; break;
            default: goto usage;
            }
        }
    }
    if (list_file ? argc - first != 1 : argc - first < 2) goto usage;
    if (list_file && !strcmp(list_file, "-") && opt.policy == 'i' && !opt.dry_run) {
        fprintf(stderr, "%s: -i and --files0-from=- cannot share standard input; nothing changed\n", opt.name);
        return 2;
    }
    opt.guarded = opt.parents || list_file;
    opt.mask = umask(0);
    umask(opt.mask);
    const char *target = argv[argc - 1];
    Path dst;
    int error = absolute(dst, target);
    struct stat st;
    bool into = false;
    if (!error && opt.guarded) error = plain_directories(dst);
    if (!error) {
        if (!RETRY(stat(dst, &st))) into = S_ISDIR(st.st_mode);
        else if (errno != ENOENT) error = errno;
        if (!error && !into && (opt.guarded || argc - first > 2 || target[strlen(target) - 1] == '/')) error = ENOTDIR;
    }
    Version base = {0};
    if (!error && into) error = directory_version(dst, &base);
    if (!error && opt.guarded) {
        strcpy(opt.base_path, dst);
        opt.base = base;
    }
    int count = argc - first - 1;
    char **sources = argv + first;
    Version manifest = {0};
    Path journal = "", list_pathname = "";
    if (!error && opt.journal) error = recovery_path(journal);
    if (!error && list_file) {
        if (read_list(list, list_file, &count, &manifest)) return 1;
        if (!count) return 0;
        sources = list->paths;
        if (move || opt.journal) {
            if (move) error = recovery_path(journal);
            if (!error && strcmp(list_file, "-")) {
                error = absolute(list_pathname, list_file);
                if (!error) {
                    Path folder;
                    strcpy(folder, list_pathname);
                    parent_path(folder);
                    error = plain_directories(folder);
                }
                if (!error) error = verify(list_pathname, -1, manifest);
                if (!error && overlaps(list_pathname, journal)) error = conflict(list_pathname, journal);
            }
            if (error) {
                fprintf(stderr, "%s: planning file list '%s': %s; nothing changed\n", opt.name, list_file, reason(error));
                return 1;
            }
        }
    }
    Operation *plan = error ? NULL : calloc(count, sizeof(*plan));
    if (!plan) {
        fprintf(stderr, "%s: planning '%s': %s; nothing changed\n", opt.name, target, reason(error ? error : ENOMEM));
        return 1;
    }
    Binding *index[BUCKETS] = {0};
    Binding input_list;
    if (manifest.filesystem)
        bind_name(index, &input_list, &manifest, list_file, NULL, NULL);
    bool conflicts = false;
    /* Keep phase barriers across operands, including a full recheck after
     * interactive prompts. Previews can continue with independent operands. */
    for (enum { PATHS, PREPARE, APPROVE, VALIDATE } phase = PATHS; phase <= VALIDATE; ++phase) {
        for (int i = 0; i < count; ++i) {
            if (plan[i].invalid) continue;
            Entry *e = &plan[i].root;
            opt.failed = NULL;
            switch (phase) {
            case PATHS:
                error = operand(&plan[i], sources[i], dst, into, base);
                if (!error) error = check_paths(plan, i);
                if (!error) error = protect_path(e, journal);
                if (!error) error = protect_path(e, list_pathname);
                break;
            case PREPARE: error = prepare(e, e, index); break;
            case APPROVE: error = approve(e, plan, count); break;
            case VALIDATE: error = validate_plan(e); break;
            }
            if (!error) continue;
            const char *from = opt.failed ? opt.failed->src : phase == PATHS ? sources[i] : e->src;
            const char *to = opt.failed ? opt.failed->dst : e->dst[0] ? e->dst : target;
            DisplayPath src, dest;
            fprintf(stderr, "%s: planning '%s' -> '%s': %s; nothing changed\n", opt.name,
                    list_file ? display(src, from) : from, list_file ? display(dest, to) : to, reason(error));
            if (!opt.dry_run) goto done;
            conflicts = plan[i].invalid = true;
        }
        if (phase == PATHS && opt.parents) {
            error = group_parents(&plan, &count);
            for (int i = 0; !error && opt.journal && i < count; ++i)
                error = protect_path(&plan[i].root, journal);
            if (error) {
                fprintf(stderr, "%s: planning parents for '%s': %s; nothing changed\n", opt.name,
                        opt.failed ? opt.failed->dst : target, reason(error));
                goto done;
            }
        }
    }
    error = capacity(plan, count, NULL);
    int space_error = 0;
    if (error) {
        const Entry *failed = opt.failed ? opt.failed : &plan[0].root;
        fprintf(stderr, "%s: planning '%s' -> '%s': %s; nothing changed\n", opt.name,
                 failed->src, failed->dst, reason(error));
        if (!opt.journal || opt.dry_run || error != ENOSPC) goto done;
        space_error = error;
    }
    if (manifest.filesystem) {
        error = verify(list_file, !strcmp(list_file, "-") ? STDIN_FILENO : -1, manifest);
        if (error) {
            fprintf(stderr, "%s: file list '%s': %s; nothing changed\n", opt.name, list_file, reason(error));
            goto done;
        }
    }
    if (opt.dry_run) { error = conflicts ? EINVAL : 0; goto done; }
    opt.failed = NULL;
    if (opt.journal) {
        error = journal_copy(plan, count, space_error);
        goto done;
    }
    for (int i = 0; i < count; ++i) {
        error = transfer(&plan[i].root);
        if (!error) continue;
        const Entry *e = opt.failed;
        DisplayPath src, dest;
        fprintf(stderr, "%s: transfer stopped at '%s' -> '%s': %s\n", opt.name,
                display(src, e->src), display(dest, e->dst), reason(error));
        for (int j = 0; j < count; ++j) {
            if (move && list_file) fprintf(stderr, "record %d/%d: ", j + 1, count);
            report(&plan[j].root);
        }
        break;
    }
done:
    for (int j = 0; j < count; ++j) {
        release(plan[j].root.child);
        free(plan[j].root.backup);
    }
    free(plan);
    return error ? 1 : 0;
usage:
    if (move) fprintf(stderr, "usage: mv --list-pending | --resume ID | --abort ID\n");
    else fprintf(stderr, "usage: cp --list-pending | --resume ID | --abort ID\n"
                         "  Add --journal to either copy form to recover the entire approved plan.\n"
                         "  Keep .szpont-cp and copied data on persistent storage for restart recovery.\n"
                         "  The journal uses the account home or an existing absolute XDG_STATE_HOME.\n"
                         "  --abort keeps published copies and backups; only verified staging data is removed.\n");
    fprintf(stderr, "usage: %s [options] --files0-from=FILE [--] existing-directory\n"
                              "  Read up to %d NUL-terminated relative paths (%d bytes total); no '..' or symlink ancestors.\n"
                              "  FILE=- reads standard input and cannot prompt with -i.\n",
                      opt.name, TRANSFER_LIST_RECORDS, TRANSFER_LIST_BYTES);
    fprintf(stderr, "usage: %s [--dry-run] [-Rrp] [-i|-f|-n] [-b|--backup=numbered]%s [--] source ... destination\n"
                    "  --dry-run previews operations, conflicts and space without writing or prompting.\n"
                    "  -b saves replaced files as name~ or the first free name.~N~;\n"
                    "  --backup=numbered always uses name.~N~. Skipped files have no backup.\n",
            opt.name, move ? "" : " [--parents] [-u|--update] [--verify] [--sparse=auto|always|never]");
    if (!move) fprintf(stderr, "  --parents keeps source paths below an existing directory; no '..' or symlink ancestors.\n"
                               "  -u, --update copies missing files and replaces regular files only if the source is newer.\n"
                               "  --verify syncs and compares staged data, directory entries and links before publication.\n");
    return 2;
}

int copy_transfer(int argc, char **argv, CopyList *list) {
    return run_transfer(argc, argv, false, list);
}

int move_transfer(int argc, char **argv, TransferList *list) {
    return run_transfer(argc, argv, true, list);
}
