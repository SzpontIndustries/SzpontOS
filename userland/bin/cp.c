/* Native cp. A new subtree is published with one guarded rename. */
#include <stdbool.h>
#include <stdint.h>
#include <pwd.h>
#include <sys/file.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* Additional space at peak, excluding the already allocated destination. */
typedef struct {
    uint64_t minimum_bytes, estimated_bytes, inodes;
} TransferPeak;

/* Keep the bounded arena off the stack. List entries never
 * pass through command-line option parsing. */
enum { TRANSFER_LIST_RECORDS = 4096, TRANSFER_LIST_BYTES = 256 * 1024 };
typedef struct {
    char data[TRANSFER_LIST_BYTES];
    char *paths[TRANSFER_LIST_RECORDS];
} TransferList;
typedef enum { COPY_LIST, COPY_INSPECT, COPY_RESUME, COPY_ABORT } CopyRecovery;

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
    enum { RETAINED, REMOVAL_SYNCED } removal;
    Entry *backup;
    Binding input, output;
    Entry *parent, *child, *next, *previous, *owner;
    Entry *space_next, *link_next, *stage_root, *shared;
    Entry *previous_alias;
    unsigned journal_index, list_number; /* one-based; zero for implicit nodes */
};

typedef struct {
    Entry root;
    Path source, target; /* Resolved parents, without following leaf links. */
    bool invalid;
} Operation;

static struct {
    const char *name;
    bool inspecting;
    bool recursive, preserve, backup, numbered, dry_run, verify, update, parents, guarded, journal;
    Path base_path, retry_path;
    Version base;
    Path source_root;
    Version source_root_version;
    bool rooted_list;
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

/* Keep journal records on one line, including names read from find -print0. */
typedef char DisplayPath[4 * sizeof(Path)];
static const char *display(DisplayPath out, const char *path) {
    if (!opt.journal) return path;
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

static bool contains(const char *a, const char *b);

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
    if (!error && opt.journal && !e->parent) {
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
    if (opt.rooted_list) {
        Version root_now;
        if (RETRY(szpont_lversion(opt.source_root, &root_now))) return errno;
        if (!identical(root_now, opt.source_root_version)) return EAGAIN;
        if (!contains(opt.source_root, e->src)) return EINVAL;
        Path parent;
        strcpy(parent, e->src);
        parent_path(parent);
        int route = plain_directories(parent);
        if (route) return route;
    }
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
static int snapshot(Entry *e, Version destination, Version parent) {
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
    for (Entry *c = e->child; !error && c; c = c->next) {
        error = inspect(c);
        if (!error) error = snapshot(c, destination, parent);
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

#include "sparse_ranges.h"

static int compare_bytes(int in, int out, off_t size) {
    if (!opt.inspecting && RETRY(fsync(out))) return errno;
    return sparse_compare(in, out, size);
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
    SparseRange range = {.fd = in, .end = sparse ? 0 : size};
    uint64_t counted = 0;
    for (off_t pos = 0; pos < size;) {
        size_t count;
        int rc = sparse_window(&range, &pos, size, buffer, sizeof(buffer), &count);
        if (rc) return rc;
        if (!count) break;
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
    ssize_t extra = RETRY(pread(in, buffer, 1, size));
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
    if (!error && (opt.verify || skipped || opt.journal || e->is_backup)) {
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
        int error = check_source(e);
        if (!error) error = verify(published ? e->dst : e->tmp, -1, e->owner->copy);
        if (!error && e->shared && e->shared->stage_root != e->stage_root) {
            error = verify(e->shared->src, -1, e->shared->original);
            if (!error) error = verify(e->shared->dst, -1, e->shared->copy);
        }
        if (error) return error;
    }
    return 0;
}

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
    if (!error) error = validate(last, published);
    if (error) return error;
    if (published) return absent(root->tmp);
    return root->dest.filesystem ? verify(root->dst, -1, root->dest) : absent(root->dst);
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

static int erase(Entry *last, Entry *root) {
    for (Entry *e = last; e; e = e->previous) {
        const char *path = e->tmp;
        Version *v = &e->owner->copy;
        Version outer;
        Version *parent = e == root ? &outer : &e->parent->copy;
        int error = EAGAIN;
        for (int i = 0; i < 8; ++i) {
            unsigned long epoch = szpont_tree_epoch();
            error = check_route(root);
            if (!error) error = bound_parent(root->tmp, root->folder, &outer);

            if (error) break;
            if (!szpont_publish_tree(path, NULL, v, parent, epoch)) {
                break;
            }
            error = errno;
            if (error == EIO || error == EINTR) {
                Version after;
                unsigned long observed = szpont_tree_epoch();
                if (!bound_parent(path, *parent, &after) && after.changes == parent->changes + 1 &&
                    !absent(path) && observed == szpont_tree_epoch()) {
                    error = 0;
                }
                break;
            }
            if (error != EAGAIN || !epoch || epoch == szpont_tree_epoch()) break;
        }
        if (error) return error;
        ++parent->changes;
        if (e != e->owner) ++v->changes;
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

static int publish(Entry *root, Entry *last, int fd) {
    const char *from = root->tmp;
    Version *source = &root->owner->copy;
    for (int pass = 0; pass < 8; ++pass) {
        unsigned long epoch = szpont_tree_epoch();
        Version now;
        if (RETRY(fversion(fd, &now))) return errno;
        if (!identical(root->folder, now)) return EAGAIN;
        int error = check_names(root, last, false);
        if (error) return error;
        if (epoch != szpont_tree_epoch()) continue;
        int rc;
        if (!root->dest.filesystem)
            rc = szpont_publish_tree(from, root->dst, source, &now, epoch);
        else if (root->shared)
            /* The staged name intentionally has more than one link. */
            rc = szpont_publish_link(from, root->dst, source, &root->dest, &now, epoch);
        else
            rc = szpont_publish_sibling(from, root->dst, source, &root->dest, &now, epoch);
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
        if (*last && (root->publication == AMBIGUOUS || erase(*last, root)))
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
        int check = reconcile(root, last, 0);
        if (check) return check;
        if (!error) {
            root->durability = DURABLE;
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

static bool merging(const Entry *e) {
    return e->dest.filesystem && S_ISDIR(e->st.st_mode);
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
    if (merging(e)) {
        error = finish(fd, merge(e, e->dest));
        if (!error) e->durability = DURABLE;
        return error;
    }
    Entry *last = NULL;
    error = copy_tree(e, fd, &last);
    return close_publication(e, last, fd, error);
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

static int operand(Operation *op, const char *arg, const char *source_arg, const char *target, bool into, Version base) {
    Entry *root = &op->root;
    strcpy(root->dst, target);
    if (opt.parents) {
        int error = components(root->dst, arg, true);
        if (error) return error;
        if (!strcmp(root->dst, target)) return EINVAL;
    }
    int error = absolute(root->src, source_arg);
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
        error = snapshot(e, e->dest, e->folder);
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
            bool taken = !strcmp(b->dst, opt.retry_path);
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
    if (!error && S_ISREG(e->st.st_mode) && RETRY(access(e->src, R_OK))) return errno;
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
    e->stage_root = root;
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

static int plan_space(Volume **list, Entry *e, Entry **links) {
    opt.failed = e;
    bool merge_dir = merging(e);
    Path path;
    strcpy(path, e->dst);
    if (!merge_dir) parent_path(path);
    Volume *v = NULL;
    int error = volume_for(list, merge_dir ? e->dest : e->folder, path, &v);
    if (error) return error;
    if (opt.dry_run) {
        DisplayPath src, dst, backup;
        const char *action = e->skip ? "skip" : merge_dir ? "merge" :
                             e->prefix ? "mkdir" : "copy";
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
            error = plan_space(list, c, links);
            if (error) return error;
        }
        return 0;
    }
    if (e->backup && e->backup->publication == UNPUBLISHED) {
        error = queue_space(v, e->backup, e->backup, links);
        if (error) return error;
    }
    return queue_space(v, e, e, links);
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
    int fd = RETRY(open(e->src, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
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
    bool probe = (s->f_blocks && v->logical > available) || opt.dry_run || opt.inspecting;
    TransferPeak total = {0}, peak = {0};
    uint64_t released = 0, removed = 0;
    for (Entry *e = v->first; e; e = e->space_next) {
        if (e->stage_root) {
            uint64_t minimum = 0, estimate = v->dense && S_ISDIR(e->st.st_mode) ? 0 : v->unit;
            if (S_ISREG(e->st.st_mode)) {
                int error = measure_file(v, e, probe, &minimum, &estimate);
                if (error) { opt.failed = e; return error; }
            }
            /* Recovery discards a verified partial file before retrying it. */
            if (opt.inspecting && e->copy.filesystem) {
                struct stat st;
                if (RETRY(lstat(e->tmp, &st))) return errno;
                int error = verify(e->tmp, -1, e->copy);
                if (error) return error;
                released = add_size(released, bytes(st.st_blocks, 512));
                ++removed;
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
    if (opt.inspecting || opt.dry_run || shortage || risk) {
        FILE *out = opt.inspecting || opt.dry_run ? stdout : stderr;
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

static int capacity(Operation *plan, int count) {
    Volume *list = NULL;
    Entry *links[BUCKETS] = {0};
    int error = 0;
    for (int i = 0; !error && i < count; ++i)
        if (!plan[i].invalid) error = plan_space(&list, &plan[i].root, links);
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

/* The replay array is already in publication order. Charge only entries
 * requiring a fresh inode, using the existing parent of each staging root. */
static int remaining_entry(Volume **list, Entry *e, Entry *root) {
    Path dir;
    strcpy(dir, root->dst);
    parent_path(dir);
    Volume *v;
    int error = volume_for(list, root->folder, dir, &v);
    if (error) return error;
    if (S_ISREG(e->st.st_mode)) {
        if (e->st.st_size < 0) return EIO;
        v->logical = add_size(v->logical, rounded(e->st.st_size, v->unit));
    }
    e->stage_root = root;
    if (v->last) v->last->space_next = e;
    else v->first = e;
    v->last = e;
    return 0;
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


/* Immutable preorder plan followed by checksummed transitions. */

typedef struct {
    uint64_t magic, id, count;
    uint32_t format, record_size, uid, mask;
} JournalHeader;

typedef struct {
    Version version;
    uint32_t index, step;
    uint64_t checksum;
} JournalEvent;

typedef struct {
    Path dir, path;
    char id[24];
    int lock, fd;
    unsigned count, current;
    uint64_t checksum;
    Version manifest;
} Journal;

#define COPY_LIMIT 1000000U

static uint64_t digest(uint64_t hash, const void *bytes, size_t length) {
    const unsigned char *p = bytes;
    while (length--) hash = (hash ^ *p++) * 1099511628211ULL;
    return hash;
}

static int journal_io(int fd, void *data, size_t length, bool save) {
    char *p = data;
    while (length) {
        ssize_t n = RETRY(save ? write(fd, p, length) : read(fd, p, length));
        if (n <= 0) return n ? errno : EIO;
        p += n;
        length -= n;
    }
    return 0;
}

static int journal_close(Journal *j, int error) {
    if (j->fd >= 0) error = finish(j->fd, error);
    return j->lock < 0 ? error : finish(j->lock, error);
}

static int recovery_path(Path dir) {
    {
        const char *state = getenv("XDG_STATE_HOME");
        if (state && state[0] == '/') {
            int error = absolute(dir, state);
            return error ? error : append(dir, ".szpont-cp");
        }
    }
    struct passwd *pw = getpwuid(geteuid());
    if (!pw || !pw->pw_dir || pw->pw_dir[0] != '/') return EACCES;
    int error = absolute(dir, pw->pw_dir);
    return error ? error : append(dir, ".szpont-cp");
}

/* Lock the stable directory inode, not a PID file that survives a crash. */
static int journal_directory(Journal *j, bool create_dir) {
    *j = (Journal){.fd = -1, .lock = -1};
    int error = recovery_path(j->dir);
    if (error) return error;
    {
        Path home;
        strcpy(home, j->dir);
        parent_path(home);
        error = plain_directories(home);
        if (error) return error;
    }
    if (create_dir) {
        mode_t mask = umask(0077);
        error = mkdir(j->dir, 0700) ? errno : 0;
        umask(mask);
        if (error && error != EEXIST) return error;
    }
    j->lock = RETRY(open(j->dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (j->lock < 0) return errno;
    struct stat st;
    if (fstat(j->lock, &st)) return errno;
    if (st.st_uid != geteuid() || (st.st_mode & 0777) != 0700) return EACCES;
    if (RETRY(flock(j->lock, LOCK_EX | LOCK_NB))) return errno == EAGAIN ? EBUSY : errno;
    if (create_dir) {
        Version home;
        Path parent;
        strcpy(parent, j->dir);
        parent_path(parent);
        error = directory_version(parent, &home);
        if (!error) error = sync_parent(j->dir, home);
    }
    return error;
}

static bool valid_id(const char *id) {
    return strlen(id) == 16 && strspn(id, "0123456789abcdef") == 16;
}

static int journal_path(Journal *j, const char *id) {
    if (!valid_id(id)) return EINVAL;
    strcpy(j->path, j->dir);
    return append(j->path, id);
}

static unsigned node_count(Entry *e) {
    unsigned n = 1 + !!e->backup;
    for (Entry *c = e->child; c && n <= COPY_LIMIT; c = c->next) n += node_count(c);
    return n;
}

static int journal_draft(Journal *j, uint64_t *id, Path draft) {
    if (RETRY(getrandom(id, sizeof(*id), 0)) != sizeof(*id)) return EIO;
    snprintf(j->id, sizeof(j->id), "%016lx", (unsigned long)*id);
    int error = journal_path(j, j->id);
    if (error) return error;
    /* A failed initial write must not expose a half-plan as recoverable. */
    strcpy(draft, j->dir);
    char name[32];
    snprintf(name, sizeof(name), ".%s.new", j->id);
    if ((error = append(draft, name))) return error;
    mode_t mask = umask(0077);
    j->fd = RETRY(open(draft, O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW, 0600));
    error = j->fd < 0 ? errno : 0;
    umask(mask);
    return error;
}

static int publish_draft(Journal *j, const char *draft, int error) {
    if (!error && RETRY(fsync(j->fd))) error = errno;
    Version dir, file;
    unsigned long epoch = szpont_tree_epoch();
    if (fversion(j->fd, &file) || fversion(j->lock, &dir)) return error ? error : errno;
    if (error) {
        szpont_publish_tree(draft, NULL, &file, &dir, epoch);
        return error;
    }
    if (szpont_publish_tree(draft, j->path, &file, &dir, epoch)) return errno;
    return RETRY(fsync(j->lock)) ? errno : 0;
}

static bool safe_path(const char *p) {
    Path normalized;
    return memchr(p, 0, sizeof(Path)) && p[0] == '/' && p[1] &&
           !absolute(normalized, p) && !strcmp(normalized, p);
}

/* Only the single recorded metadata operation may advance this counter. */
enum { OWNER_INTENT = 1, MODE_INTENT, TIMES_INTENT };
static int recover_metadata(Entry *e, unsigned step, Version *version) {
    Version now;
    struct stat st;
    if (szpont_lversion(e->tmp, &now) || lstat(e->tmp, &st)) return errno;
    if (!identical(now, e->copy)) return EAGAIN;
    *version = now;
    if (now.changes == e->copy.changes) return 0;
    if (now.changes != e->copy.changes + 1) return EAGAIN;
    switch (step) {
    case OWNER_INTENT:
        if (st.st_uid != e->st.st_uid || st.st_gid != e->st.st_gid) return EAGAIN;
        break;
    case MODE_INTENT: {
        bool preserve = opt.preserve && !e->is_backup;
        mode_t mode = e->is_backup ? 0600 : e->st.st_mode & (preserve ? 07777 : (0777 & ~opt.mask));
        if (preserve && geteuid() && (st.st_uid != e->st.st_uid || st.st_gid != e->st.st_gid)) mode &= ~(S_ISUID | S_ISGID);
        if ((st.st_mode & 07777) != mode) return EAGAIN;
        break;
    }
    case TIMES_INTENT:
        if (st.st_mtime != e->st.st_mtime || (st.st_mtim.tv_nsec && st.st_mtim.tv_nsec != e->st.st_mtim.tv_nsec))
            return EAGAIN;
        break;
    default: return EAGAIN;
    }
    return 0;
}

/* Only an exclusive, journaled inode may be retried. Compare a killed
 * writer's prefix and replay its sparse write count before cleanup. */
static int recover_prefix(Entry *e, bool metadata, Version *version) {
    int in = RETRY(open(e->src, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (in < 0) return errno;
    int out = RETRY(open(e->tmp, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (out < 0) return finish(in, errno);
    struct stat st;
    Version now;
    int error = verify(NULL, in, e->original);
    if (!error && (fversion(out, &now) || fstat(out, &st))) error = errno;
    if (!error && (!identical(now, e->copy) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
                   st.st_size < 0 || st.st_size > e->st.st_size)) error = EAGAIN;
    if (!error) error = compare_bytes(in, out, st.st_size);
    uint64_t changes = 0;
    if (!error && !metadata && st.st_size)
        error = copy_stream(e, in, REPLAY_PREFIX, NULL, st.st_size, &changes);
    if (!error && now.changes != e->copy.changes + changes) error = EAGAIN;
    if (!error) error = verify(NULL, in, e->original);
    if (!error) error = verify(NULL, out, now);
    if (!error) *version = now;
    return finish(out, finish(in, error));
}

/* A copy owns one immutable plan for all operands.
 * Its log describes staging and publication, never removal of a source. */
#define COPY_MAGIC 0x535a50434f505931ULL
#define NO_NODE UINT32_MAX
#define RETRY_SKIPPED (NO_NODE - 1)
#define RETRY_CONFLICT (NO_NODE - 2)

enum { COPY_PRESERVE = 1, COPY_VERIFY = 2, COPY_GUARDED = 4 };
enum { CD_PREFIX = 1, CD_SKIP = 2, CD_BACKUP = 4 };

typedef struct {
    JournalHeader common;
    Path base_path;
    Version base;
    uint32_t flags, sparse;
} CopyHeader;

typedef struct {
    Path src, dst;
    struct stat st;
    Version original, folder, source_folder, dest;
    uint32_t parent, root, shared, alias, flags;
} CopyRecord;

enum CopyStep {
    CP_CREATED, CP_DATA, CP_PARTIAL, CP_OWNER, CP_MODE, CP_TIMES, CP_READY,
    CP_LINK, CP_LINKED, CP_PUBLISH, CP_PUBLISHED, CP_CONFIRM,
    CP_REMOVE, CP_REMOVED, CP_NO_CHANGE, CP_CANCEL, CP_UNSEAL, CP_UNSEALED, CP_REPORT, CP_REPORT_RETRY
};

typedef struct {
    Entry e;
    unsigned root, end, metadata;
    Entry *replacement, *next_alias;
    bool data, partial, ready;
} CopyNode;

typedef struct {
    Path path;
    Version parent, input;
    uint32_t count, bytes;
} RetryHeader;

typedef struct {
    RetryHeader header;
    Version current, previous;
    uint32_t node[TRANSFER_LIST_RECORDS];
    char data[TRANSFER_LIST_BYTES];
} RetryManifest;

typedef struct {
    Journal file;
    RetryManifest *retry;
    CopyNode *nodes;
    JournalEvent intent;
    bool pending, cancelling;
    unsigned prepared, published, confirmed, publications;
    const char *problem;
} CopyJournal;

static CopyJournal *copy_writer;
static int list_path(const char *path);

static int copy_tmp(Journal *j, Entry *e, unsigned root) {
    if (root == e->journal_index) {
        char name[48];
        snprintf(name, sizeof(name), ".szpcp-%s-%u", j->id, root);
        strcpy(e->tmp, e->dst);
        parent_path(e->tmp);
        return append(e->tmp, name);
    }
    strcpy(e->tmp, e->parent->tmp);
    return append(e->tmp, leaf(e->dst));
}

static int save_copy(CopyJournal *c, Entry *e, unsigned parent, unsigned root, bool skip) {
    int error = 0;
    if (e->backup) error = save_copy(c, e->backup, parent, NO_NODE, false);
    if (error) return error;
    Journal *j = &c->file;
    unsigned i = e->journal_index = j->current++;
    if (c->retry && e->list_number) c->retry->node[e->list_number - 1] = i;
    if (root == NO_NODE) root = i;
    CopyRecord r = { .st = e->st, .original = e->original, .folder = e->folder,
        .source_folder = e->source_folder, .dest = e->dest, .parent = parent, .root = root,
        .shared = e->shared ? e->shared->journal_index : NO_NODE,
        .alias = e->previous_alias ? e->previous_alias->journal_index : NO_NODE,
        .flags = (e->prefix ? CD_PREFIX : 0) | (skip || e->skip ? CD_SKIP : 0) | (e->is_backup ? CD_BACKUP : 0) };
    strcpy(r.src, e->src);
    strcpy(r.dst, e->dst);
    if (!(r.flags & CD_SKIP) && !merging(e)) {
        /* A backup's logical parent is the same merge as its replacement. */
        error = copy_tmp(j, e, root);
        if (!error && i == root) error = absent(e->tmp);
        if (error) return error;
    }
    j->checksum = digest(j->checksum, &r, sizeof(r));
    error = journal_io(j->fd, &r, sizeof(r), true);
    for (Entry *child = e->child; !error && child; child = child->next)
        error = save_copy(c, child, i, merging(e) ? NO_NODE : root, r.flags & CD_SKIP);
    return error;
}

static int start_copy(CopyJournal *c, Operation *plan, int count) {
    Journal *j = &c->file;
    CopyHeader h = { .common = { .magic = COPY_MAGIC, .format = 1, .record_size = sizeof(CopyRecord),
        .uid = geteuid(), .mask = opt.mask }, .base = opt.base, .sparse = opt.sparse,
        .flags = (opt.preserve ? COPY_PRESERVE : 0) | (opt.verify ? COPY_VERIFY : 0) |
                 (opt.guarded ? COPY_GUARDED : 0) };
    if (c->retry) h.common.format = 2;
    strcpy(h.base_path, opt.base_path);
    for (int i = 0; i < count; ++i) {
        if (plan[i].invalid) continue;
        if ((h.common.count += node_count(&plan[i].root)) > COPY_LIMIT) return E2BIG;
    }
    Path draft;
    int error = journal_draft(j, &h.common.id, draft);
    if (error) return error;
    j->checksum = digest(COPY_MAGIC, &h, sizeof(h));
    error = journal_io(j->fd, &h, sizeof(h), true);
    if (!error && c->retry) {
        RetryHeader *r = &c->retry->header;
        j->checksum = digest(j->checksum, r, sizeof(*r));
        error = journal_io(j->fd, r, sizeof(*r), true);
    }
    for (int i = 0; !error && i < count; ++i)
        if (!plan[i].invalid) error = save_copy(c, &plan[i].root, NO_NODE, NO_NODE, false);
    if (!error && c->retry) {
        RetryManifest *r = c->retry;
        size_t bytes = r->header.count * sizeof(*r->node);
        j->checksum = digest(j->checksum, r->node, bytes);
        j->checksum = digest(j->checksum, r->data, r->header.bytes);
        error = journal_io(j->fd, r->node, bytes, true);
        if (!error) error = journal_io(j->fd, r->data, r->header.bytes, true);
    }
    if (!error) error = journal_io(j->fd, &j->checksum, sizeof(j->checksum), true);
    return publish_draft(j, draft, error);
}

static int restore_copy(CopyJournal *c, unsigned i, const CopyRecord *r) {
    if (!safe_path(r->src) || !safe_path(r->dst) || !r->original.filesystem || r->root > i ||
        (r->flags & ~(CD_PREFIX | CD_SKIP | CD_BACKUP)) ||
        (r->parent != NO_NODE && r->parent >= i) || (r->shared != NO_NODE && r->shared >= i) ||
        (r->alias != NO_NODE && r->alias >= i)) return EINVAL;
    CopyNode *n = &c->nodes[i];
    Entry *e = &n->e;
    n->root = r->root;
    n->end = i + 1;
    e->journal_index = i;
    e->owner = e;
    e->st = r->st;
    e->original = r->original;
    e->folder = r->folder;
    e->source_folder = r->source_folder;
    e->dest = r->dest;
    e->skip = r->flags & CD_SKIP;
    e->is_backup = r->flags & CD_BACKUP;
    e->prefix = r->flags & CD_PREFIX;
    strcpy(e->src, r->src);
    strcpy(e->dst, r->dst);
    if (r->parent != NO_NODE) {
        e->parent = &c->nodes[r->parent].e;
        if (!S_ISDIR(e->parent->st.st_mode)) return EINVAL;
    }
    if (r->root != i && (!e->parent || c->nodes[r->parent].root != r->root)) return EINVAL;
    if (r->shared != NO_NODE) {
        e->shared = &c->nodes[r->shared].e;
        if (!S_ISREG(e->st.st_mode) || !identical(e->original, e->shared->original)) return EINVAL;
    }
    if (r->alias != NO_NODE) {
        CopyNode *prev = &c->nodes[r->alias];
        if (prev->next_alias || !identical(prev->e.dest, e->dest)) return EINVAL;
        prev->next_alias = e;
    }
    if (i && c->nodes[i-1].e.is_backup) {
        CopyNode *b = &c->nodes[i-1];
        if (e->is_backup || strcmp(b->e.src, e->dst) || !identical(b->e.original, e->dest)) return EINVAL;
        b->replacement = e;
        e->backup = &b->e;
    }
    if (!e->skip && !merging(e)) return copy_tmp(&c->file, e, r->root);
    return 0;
}

static Version *copy_parent(CopyNode *n) {
    Entry *e = &n->e;
    if (!e->parent) return &e->folder;
    return n->root == e->journal_index ? &e->parent->dest : &e->parent->copy;
}

static int copy_reduce(CopyJournal *c, JournalEvent ev) {
    if (ev.index >= c->file.count) return EINVAL;
    CopyNode *n = &c->nodes[ev.index];
    Entry *e = &n->e;
    Version *parent = copy_parent(n);
    switch (ev.step) {
    case CP_REPORT: case CP_REPORT_RETRY:
        if (!c->retry || !ev.version.filesystem) return EINVAL;
        if (ev.step == CP_REPORT) c->retry->previous = c->retry->current;
        c->retry->current = ev.version;
        break;
    case CP_CREATED:
        if (e->copy.filesystem || !ev.version.filesystem) return EINVAL;
        e->copy = ev.version;
        ++parent->changes;
        break;
    case CP_DATA: case CP_PARTIAL: case CP_OWNER: case CP_MODE: case CP_TIMES: case CP_READY:
        if (!identical(e->copy, ev.version)) return EINVAL;
        e->copy = ev.version;
        n->data |= ev.step == CP_DATA;
        n->partial |= ev.step == CP_PARTIAL;
        n->metadata = ev.step == CP_OWNER ? OWNER_INTENT : ev.step == CP_MODE ? MODE_INTENT :
                      ev.step == CP_TIMES ? TIMES_INTENT : 0;
        n->ready = ev.step == CP_READY;
        if (n->ready && n->root == ev.index) ++c->prepared;
        break;
    case CP_LINK: case CP_PUBLISH: case CP_REMOVE: case CP_UNSEAL:
        if (c->pending) return EINVAL;
        c->pending = true;
        c->intent = ev;
        break;
    case CP_UNSEALED:
        if (!c->pending || c->intent.step != CP_UNSEAL || c->intent.index != ev.index ||
            !identical(e->copy, ev.version)) return EINVAL;
        e->copy = ev.version;
        n->metadata = 0;
        c->pending = false;
        break;
    case CP_LINKED:
        if (!c->pending || c->intent.step != CP_LINK || !e->shared || c->intent.index != ev.index) return EINVAL;
        e->owner = e->shared->owner;
        ++e->owner->copy.changes;
        ++parent->changes;
        n->ready = true;
        if (n->root == ev.index) ++c->prepared;
        c->pending = false;
        break;
    case CP_PUBLISHED:
        if (!c->pending || c->intent.step != CP_PUBLISH || c->intent.index != ev.index) return EINVAL;
        *parent = ev.version;
        e->publication = PUBLISHED;
        ++c->published;
        for (Entry *a = n->next_alias; a; a = c->nodes[a->journal_index].next_alias) {
            ++a->dest.changes;
            if (a->backup) ++a->backup->original.changes;
        }
        c->pending = false;
        break;
    case CP_CONFIRM:
        if (e->publication != PUBLISHED || e->durability == DURABLE) return EINVAL;
        e->durability = DURABLE;
        ++c->confirmed;
        break;
    case CP_REMOVED:
        if (!c->pending || c->intent.step != CP_REMOVE || c->intent.index != ev.index) return EINVAL;
        *parent = ev.version;
        /* Even the owner name can be discarded while a published hardlink
         * survives. Keep the shared inode version in that owner record. */
        if (S_ISREG(e->st.st_mode)) ++e->owner->copy.changes;
        if (n->ready && n->root == ev.index) --c->prepared;
        n->ready = false;
        e->removal = REMOVAL_SYNCED;
        n->metadata = 0;
        if (!c->cancelling) {
            e->removal = RETAINED;
            e->copy = (Version){0};
            n->data = n->partial = false;
        }
        c->pending = false;
        break;
    case CP_NO_CHANGE:
        if (!c->pending || c->intent.index != ev.index) return EINVAL;
        c->pending = false;
        break;
    case CP_CANCEL:
        if (c->cancelling) return EINVAL;
        c->cancelling = true;
        break;
    default: return EINVAL;
    }
    return 0;
}

static int copy_log(CopyJournal *c, Entry *e, enum CopyStep step, Version version) {
    Journal *j = &c->file;
    JournalEvent ev = { .index = e->journal_index, .step = step, .version = version };
    if (opt.inspecting) return copy_reduce(c, ev);
    ev.checksum = digest(j->checksum, &ev, sizeof(ev));
    int error = verify(j->path, -1, j->manifest);
    if (error) return error;
    ssize_t wrote = RETRY(write(j->fd, &ev, sizeof(ev)));
    if (wrote != sizeof(ev)) return wrote < 0 ? errno : EIO;
    Version now = j->manifest;
    ++now.changes;
    if (RETRY(fsync(j->fd))) return errno;
    if ((error = verify(j->path, -1, now))) return error;
    j->manifest = now;
    j->checksum = ev.checksum;
    return copy_reduce(c, ev);
}

/* Reserve the creation record before creating a name. In particular, a full
 * journal volume must fail before leaving an unregistered staging inode. */
static int reserve_creation(CopyJournal *c) {
    Journal *j = &c->file;
    JournalEvent empty = {0};
    int error = verify(j->path, -1, j->manifest);
    if (error) return error;
    off_t off = RETRY(lseek(j->fd, 0, SEEK_CUR));
    if (off < 0) return errno;
    error = journal_io(j->fd, &empty, sizeof(empty), true);
    if (!error && RETRY(fsync(j->fd))) error = errno;
    Version now;
    if (!error && (RETRY(fversion(j->fd, &now)) || RETRY(lseek(j->fd, off, SEEK_SET)) < 0)) error = errno;
    if (!error && !identical(now, j->manifest)) error = EAGAIN;
    if (!error) error = verify(j->path, -1, now);
    if (!error) j->manifest = now;
    return error;
}

static int record_creation(Entry *e) {
    if (!opt.journal) return 0;
    Version created = e->copy;
    e->copy = (Version){0};
    Version folder = *copy_parent(&copy_writer->nodes[e->journal_index]);
    int barrier = folder.filesystem != copy_writer->file.manifest.filesystem ? sync_parent(e->tmp, folder) : 0;
    int error = copy_log(copy_writer, e, CP_CREATED, created);
    return error ? error : barrier;
}

static int record_data(Entry *e) {
    return copy_log(copy_writer, e, CP_DATA, e->copy);
}

static int record_metadata(Entry *e, enum MetadataStep step) {
    if (!opt.journal) return 0;
    return copy_log(copy_writer, e, step == SET_OWNER ? CP_OWNER : step == SET_MODE ? CP_MODE : CP_TIMES, e->copy);
}

static int load_copy(CopyJournal *c, bool list) {
    Journal *j = &c->file;
    struct stat st;
    if (RETRY(fversion(j->fd, &j->manifest)) || RETRY(fstat(j->fd, &st))) return errno;
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) || st.st_nlink != 1) return EACCES;
    if (RETRY(lseek(j->fd, 0, SEEK_SET)) < 0) return errno;
    CopyHeader h;
    int error = journal_io(j->fd, &h, sizeof(h), false);
    if (error) return error;
    JournalHeader *p = &h.common;
    snprintf(j->id, sizeof(j->id), "%016lx", (unsigned long)p->id);
    if (p->magic != COPY_MAGIC || (p->format != 1 && p->format != 2) || p->record_size != sizeof(CopyRecord) || p->uid != geteuid() ||
        !p->count || p->count > COPY_LIMIT || p->mask > 0777 || strcmp(j->id, leaf(j->path)) ||
        h.sparse > SPARSE_NEVER || (h.flags & ~(COPY_PRESERVE | COPY_VERIFY | COPY_GUARDED))) return EINVAL;
    uint64_t size = sizeof(h) + p->count * sizeof(CopyRecord) + sizeof(uint64_t);
    if (st.st_size < 0 || (uint64_t)st.st_size < size) return EINVAL;
    opt.preserve = h.flags & COPY_PRESERVE;
    opt.verify = h.flags & COPY_VERIFY;
    opt.guarded = h.flags & COPY_GUARDED;
    opt.mask = p->mask;
    opt.sparse = h.sparse;
    if (opt.guarded) {
        if (!h.base.filesystem || (!safe_path(h.base_path) &&
            (h.base_path[0] != '/' || h.base_path[1]))) return EINVAL;
        opt.base = h.base;
        strcpy(opt.base_path, h.base_path);
    }
    j->count = p->count;
    c->nodes = calloc(j->count, sizeof(*c->nodes));
    if (!c->nodes) return ENOMEM;
    j->checksum = digest(COPY_MAGIC, &h, sizeof(h));
    if (p->format == 2) {
        if (!c->retry) c->retry = calloc(1, sizeof(*c->retry));
        if (!c->retry) return ENOMEM;
        RetryHeader *r = &c->retry->header;
        if ((error = journal_io(j->fd, r, sizeof(*r), false))) return error;
        if (!safe_path(r->path) || overlaps(j->dir, r->path) || !r->parent.filesystem ||
            !r->count || r->count > TRANSFER_LIST_RECORDS || r->bytes > TRANSFER_LIST_BYTES) return EINVAL;
        j->checksum = digest(j->checksum, r, sizeof(*r));
        size += sizeof(*r) + r->bytes + r->count * sizeof(uint32_t);
        if ((uint64_t)st.st_size < size) return EINVAL;
    }
    for (unsigned i = 0; i < j->count; ++i) {
        CopyRecord r;
        if ((error = journal_io(j->fd, &r, sizeof(r), false))) return error;
        j->checksum = digest(j->checksum, &r, sizeof(r));
        if ((error = restore_copy(c, i, &r))) return error;
    }
    if (c->retry) {
        RetryManifest *r = c->retry;
        size_t bytes = r->header.count * sizeof(*r->node);
        if ((error = journal_io(j->fd, r->node, bytes, false)) ||
            (error = journal_io(j->fd, r->data, r->header.bytes, false))) return error;
        j->checksum = digest(j->checksum, r->node, bytes);
        j->checksum = digest(j->checksum, r->data, r->header.bytes);
        char *name = r->data, *end = name + r->header.bytes;
        for (unsigned k = 0; k < r->header.count; ++k) {
            if ((r->node[k] >= j->count && r->node[k] < RETRY_SKIPPED) || !memchr(name, 0, end - name) ||
                strlen(name) >= sizeof(Path) || list_path(name)) return EINVAL;
            name += strlen(name) + 1;
        }
        if (name != end) return EINVAL;
    }
    uint64_t checksum;
    error = journal_io(j->fd, &checksum, sizeof(checksum), false);
    if (error || checksum != j->checksum) return EIO;
    for (unsigned i = j->count; i-- > 0;) {
        CopyNode *n = &c->nodes[i];
        Entry *e = &n->e;
        if (e->is_backup && !n->replacement) return EINVAL;
        if (e->parent && !e->is_backup) {
            CopyNode *parent = &c->nodes[e->parent->journal_index];
            if (parent->end < n->end) parent->end = n->end;
            e->next = e->parent->child;
            e->parent->child = e;
        }
        if (!e->skip && e->tmp[0] && n->root == i) ++c->publications;
    }
    while ((uint64_t)st.st_size - size >= sizeof(JournalEvent)) {
        JournalEvent ev;
        if ((error = journal_io(j->fd, &ev, sizeof(ev), false))) return error;
        JournalEvent empty = {0};
        if ((uint64_t)st.st_size - size == sizeof(ev) && !memcmp(&ev, &empty, sizeof(ev))) break;
        checksum = ev.checksum;
        ev.checksum = 0;
        if (checksum != digest(j->checksum, &ev, sizeof(ev))) return EIO;
        j->checksum = checksum;
        if ((error = copy_reduce(c, ev))) return error;
        size += sizeof(ev);
    }
    if ((error = verify(j->path, -1, j->manifest))) return error;
    /* A short final append was never allowed to authorize a mutation. */
    if (!list && size != (uint64_t)st.st_size) {
        if (RETRY(ftruncate(j->fd, size)) || RETRY(fsync(j->fd)) || RETRY(fversion(j->fd, &j->manifest))) return errno;
    }
    if (!list && RETRY(lseek(j->fd, size, SEEK_SET)) < 0) return errno;
    return verify(j->path, -1, j->manifest);
}

static int copy_expected(const char *path, Version expected) {
    int error = expected.filesystem ? verify(path, -1, expected) : absent(path);
    return error == ENOENT ? EAGAIN : error;
}

static bool same_version(Version a, Version b) {
    return identical(a, b) && a.changes == b.changes;
}

static int copy_bound(const char *path, Version expected, Version *now) {
    Path dir;
    strcpy(dir, path);
    parent_path(dir);
    int error = plain_directories(dir);
    if (!error) error = bound_parent(path, expected, now);
    if (error == EIO && !opt.inspecting) {
        /* Ext2 suppresses version queries after a failed flush until a
         * successful barrier. Retry the barrier before trusting any name. */
        int fd = RETRY(open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        if (fd < 0) return errno;
        error = finish(fd, RETRY(fsync(fd)) ? errno : 0);
        if (!error) error = bound_parent(path, expected, now);
    }
    return error == ENOENT ? EAGAIN : error;
}

static const char *copy_location(CopyJournal *c, Entry *e) {
    return c->nodes[c->nodes[e->journal_index].root].e.publication == PUBLISHED ? e->dst : e->tmp;
}

static int copy_problem(CopyJournal *c, const char *path, int error) {
    if (error) c->problem = path;
    return error == ENOENT ? EAGAIN : error;
}

static int copy_source(CopyJournal *c, Entry *e) {
    CopyNode *n = &c->nodes[e->journal_index];
    if (e->is_backup && n->replacement->publication == PUBLISHED) return 0;
    Version now, parent = e->source_folder;
    if (e->parent && !e->is_backup) parent = e->parent->original;
    int error = copy_bound(e->src, parent, &now);
    if (!error) error = check_source(e);
    return copy_problem(c, e->src, error);
}

/* Check children as well as the root inode: editing a file inside a directory
 * need not change the directory's version. */
static int copy_tree_names(CopyJournal *c, CopyNode *root, bool published) {
    Entry *e = &root->e;
    for (unsigned k = e->journal_index; k < root->end; ++k) {
        Entry *x = &c->nodes[k].e;
        if (!c->nodes[k].ready || c->nodes[k].root != e->journal_index) return EIO;
        const char *path = published ? x->dst : x->tmp;
        int error = copy_expected(path, x->owner->copy);
        if (error) return copy_problem(c, path, error);
    }
    return published ? copy_expected(e->tmp, (Version){0}) : copy_expected(e->dst, e->dest);
}

/* Resolve exactly one logged namespace intent. A name, inode version and
 * parent must agree; an occupied staging name is never adopted by spelling. */
static int settle_copy(CopyJournal *c, bool cancel) {
    if (!c->pending) return 0;
    CopyNode *n = &c->nodes[c->intent.index];
    Entry *e = &n->e;
    Version before = c->intent.version, now;
    unsigned long epoch = szpont_tree_epoch();
    CopyNode *root = &c->nodes[n->root];
    int error = copy_bound(root->e.tmp, *copy_parent(root), &now);
    if (!error) error = copy_bound(e->tmp, before, &now);
    if (error) return copy_problem(c, e->tmp, error);
    if (c->intent.step == CP_UNSEAL) {
        struct stat st;
        if (RETRY(szpont_lversion(e->tmp, &now)) || RETRY(lstat(e->tmp, &st))) error = errno;
        if (!error && (!identical(now, e->copy) || !S_ISDIR(st.st_mode) ||
            (now.changes != e->copy.changes &&
            (now.changes != e->copy.changes + 1 || (st.st_mode & 07777) != 0700)))) error = EAGAIN;
        if (!error && epoch != szpont_tree_epoch()) error = EAGAIN;
        if (!opt.inspecting && !error && now.changes != e->copy.changes) error = sync_parent(e->tmp, before);
        if (!error) error = copy_log(c, e, now.changes == e->copy.changes ? CP_NO_CHANGE : CP_UNSEALED, now);
        return copy_problem(c, e->tmp, error);
    }
    bool unchanged = same_version(before, now);
    enum CopyStep done;
    switch (c->intent.step) {
    case CP_PUBLISH:
        done = CP_PUBLISHED;
        /* During cancellation a verified staging inode proves the rename
         * did not take place, even if someone edited its intended target. */
        if (cancel && !verify(e->tmp, -1, e->owner->copy)) {
            unchanged = true;
            error = 0;
        } else {
            if (!unchanged && now.changes != before.changes + 1 &&
                (!e->dest.filesystem || now.changes != before.changes + 2)) return copy_problem(c, e->dst, EAGAIN);
            error = copy_tree_names(c, n, !unchanged);
        }
        break;
    case CP_REMOVE:
        done = CP_REMOVED;
        if (!unchanged && now.changes != before.changes + 1) return copy_problem(c, e->tmp, EAGAIN);
        error = copy_expected(e->tmp, unchanged ? e->owner->copy : (Version){0});
        break;
    case CP_LINK: {
        done = CP_LINKED;
        if (!e->shared || (!unchanged && now.changes != before.changes + 1)) return copy_problem(c, e->tmp, EAGAIN);
        Version owner = e->shared->owner->copy;
        if (!unchanged) ++owner.changes;
        error = copy_expected(copy_location(c, e->shared), owner);
        if (!error) error = copy_expected(e->tmp, unchanged ? (Version){0} : owner);
        break;
    }
    default: return EINVAL;
    }
    if (!error && epoch != szpont_tree_epoch()) error = EAGAIN;
    if (error) return copy_problem(c, e->tmp, error);
    /* The destination volume may differ from the journal's volume. Flush
     * the namespace first, or replay could see a logged rename rolled back. */
    if (!opt.inspecting && !unchanged) error = sync_parent(e->tmp, now);
    if (!error) error = copy_log(c, e, unchanged ? CP_NO_CHANGE : done, now);
    return copy_problem(c, e->tmp, error);
}

static int copy_partial(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    if (n->ready || e->removal == REMOVAL_SYNCED || !e->copy.filesystem) return 0;
    CopyNode *root = &c->nodes[n->root];
    Version parent;
    int error = copy_bound(root->e.tmp, *copy_parent(root), &parent);
    if (!error) error = copy_bound(e->tmp, *copy_parent(n), &parent);
    if (error) return copy_problem(c, e->tmp, error);
    Version now = e->copy;
    if (n->metadata) error = recover_metadata(e, n->metadata, &now);
    else if (S_ISREG(e->st.st_mode) && !n->data && !n->partial) {
        /* If the exact creation version survived, no file data was written. */
        if (verify(e->tmp, -1, now)) {
            error = copy_source(c, e);
            if (!error) error = recover_prefix(e, false, &now);
        }
    }
    if (!error && !same_version(now, e->copy))
        error = copy_log(c, e, n->metadata == OWNER_INTENT ? CP_OWNER :
                         n->metadata == MODE_INTENT ? CP_MODE : n->metadata == TIMES_INTENT ? CP_TIMES : CP_PARTIAL, now);
    return copy_problem(c, e->tmp, error);
}

static int check_copy_entry(CopyJournal *c, unsigned i) {
    CopyNode *n = &c->nodes[i], *root = &c->nodes[n->root];
    Entry *e = &n->e;
    if (e->skip) return 0;
    int error = copy_source(c, e);
    if (error) return error;
    const char *path = copy_location(c, e);
    if (n == root) {
        Version now;
        error = copy_bound(e->dst, *copy_parent(n), &now);
        if (!error && e->parent && !same_version(now, *copy_parent(n))) error = EAGAIN;
        if (!error && opt.guarded) error = check_route(e);
        if (error) return copy_problem(c, e->dst, error);
        bool published = e->publication == PUBLISHED;
        const char *name = published ? e->tmp : e->dst;
        error = copy_expected(name, published ? (Version){0} : e->dest);
        if (error) return copy_problem(c, name, error);
    }
    if (path[0]) {
        error = copy_expected(path, e->owner->copy);
        if (error) return copy_problem(c, path, error);
    }
    return 0;
}

static int check_copy(CopyJournal *c) {
    int error = verify(c->file.path, -1, c->file.manifest);
    for (unsigned i = 0; !error && i < c->file.count; ++i) error = check_copy_entry(c, i);
    return error;
}

static int discard_copy_node(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    Version now, expected = *copy_parent(n);
    CopyNode *root = &c->nodes[n->root];
    int error = copy_bound(root->e.tmp, *copy_parent(root), &now);
    if (!error) error = copy_bound(e->tmp, expected, &now);
    if (!error && e->parent && (!c->cancelling || root != n) && !same_version(now, expected)) error = EAGAIN;
    if (!error) error = copy_log(c, e, CP_REMOVE, now);
    unsigned long epoch = szpont_tree_epoch();
    if (!error) error = copy_bound(root->e.tmp, *copy_parent(root), &expected);
    if (!error) error = copy_bound(e->tmp, now, &expected);
    if (!error && !same_version(now, expected)) error = EAGAIN;
    if (!error && RETRY(szpont_publish_tree(e->tmp, NULL, &e->owner->copy, &now, epoch))) error = errno;
    if (!error) error = settle_copy(c, c->cancelling);
    return copy_problem(c, e->tmp, error);
}

static int stage_copy_link(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    Version now, expected = *copy_parent(n);
    int error = copy_bound(e->tmp, expected, &now);
    if (!error && e->parent && !same_version(now, expected)) error = EAGAIN;
    if (!error) error = copy_log(c, e, CP_LINK, now);
    if (!error) error = copy_bound(e->tmp, now, &expected);
    if (!error && !same_version(now, expected)) error = EAGAIN;
    if (!error) error = copy_expected(e->tmp, (Version){0});
    if (!error) error = copy_expected(copy_location(c, e->shared), e->shared->owner->copy);
    if (!error && RETRY(link(copy_location(c, e->shared), e->tmp))) error = errno;
    return error ? error : settle_copy(c, false);
}

static int stage_copy_node(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    if (n->ready) return 0;
    int error = copy_source(c, e);
    if (error) return error;
    Version now, expect = *copy_parent(n);
    error = copy_bound(e->tmp, expect, &now);
    if (!error && e->parent && !same_version(now, expect)) error = EAGAIN;
    if (error) return copy_problem(c, e->tmp, error);
    if (e->shared) return copy_problem(c, e->tmp, stage_copy_link(c, n));
    if (S_ISREG(e->st.st_mode) && e->copy.filesystem && !n->data) {
        error = discard_copy_node(c, n);
        if (error) return error;
    }
    bool finalize_file = S_ISREG(e->st.st_mode) && e->copy.filesystem;
    if (!e->copy.filesystem) {
        error = reserve_creation(c);
        if (error) return copy_problem(c, c->file.path, error);
        mode_t mask = umask(0077);
        copy_writer = c;
        error = create(e, NULL);
        copy_writer = NULL;
        umask(mask);
        if (error) return copy_problem(c, e->tmp, error);
    }
    if (S_ISLNK(e->st.st_mode) && opt.verify) {
        Path a, b;
        ssize_t len = RETRY(readlink(e->src, a, sizeof(a)));
        if (len < 0) return copy_problem(c, e->src, errno);
        ssize_t got = RETRY(readlink(e->tmp, b, sizeof(b)));
        if (got < 0 || len >= (ssize_t)sizeof(a) || len != got || len != e->st.st_size || memcmp(a, b, len))
            return copy_problem(c, e->tmp, got < 0 ? errno : EAGAIN);
    }
    if (S_ISDIR(e->st.st_mode)) {
        for (Entry *child = e->child; child; child = child->next) {
            error = stage_copy_node(c, &c->nodes[child->journal_index]);
            if (error) return error;
        }
        if (opt.verify && !e->prefix) error = check_directory(e, e->src, e->original);
        if (!error && opt.verify) error = check_directory(e, e->tmp, e->copy);
        if (error) return copy_problem(c, e->tmp, error);
    }
    if (finalize_file || S_ISDIR(e->st.st_mode)) {
        int flags = O_RDONLY | O_NOFOLLOW | (finalize_file ? 0 : O_DIRECTORY);
        int fd = RETRY(open(e->tmp, flags));
        if (fd < 0 && finalize_file && errno == EACCES) fd = RETRY(open(e->tmp, O_WRONLY | O_NOFOLLOW));
        if (fd < 0) return copy_problem(c, e->tmp, errno);
        copy_writer = c;
        error = finish(fd, finalize(e, fd));
        copy_writer = NULL;
        if (error) return copy_problem(c, e->tmp, error);
    }
    return copy_problem(c, e->tmp, copy_log(c, e, CP_READY, e->copy));
}

static int confirm_copy(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    if (e->durability == DURABLE) return 0;
    Version now;
    int error = copy_bound(e->dst, *copy_parent(n), &now);
    if (!error) error = copy_tree_names(c, n, true);
    if (!error) error = sync_parent(e->dst, now);
    if (!error) error = copy_tree_names(c, n, true);
    if (!error) error = copy_log(c, e, CP_CONFIRM, now);
    return copy_problem(c, e->dst, error);
}

static int publish_copy(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    int error = stage_copy_node(c, n);
    if (error) return error;
    Version now;
    error = copy_bound(e->dst, *copy_parent(n), &now);
    if (!error && e->parent && !same_version(now, *copy_parent(n))) error = EAGAIN;
    if (!error) error = sync_parent(e->tmp, now);
    if (!error) error = copy_log(c, e, CP_PUBLISH, now);
    unsigned long epoch = szpont_tree_epoch();
    if (!error) error = check_route(e);
    Version after;
    if (!error) error = copy_bound(e->dst, now, &after);
    if (!error && !same_version(after, now)) error = EAGAIN;
    if (!error) error = copy_tree_names(c, n, false);
    for (unsigned k = e->journal_index; !error && k < n->end; ++k)
        error = copy_source(c, &c->nodes[k].e);
    if (!error && e->backup) error = copy_expected(e->backup->dst, e->backup->owner->copy);
    if (!error) {
        int rc = !e->dest.filesystem ? szpont_publish_tree(e->tmp, e->dst, &e->owner->copy, &now, epoch) :
                 e->shared ? szpont_publish_link(e->tmp, e->dst, &e->owner->copy, &e->dest, &now, epoch) :
                             szpont_publish_sibling(e->tmp, e->dst, &e->owner->copy, &e->dest, &now, epoch);
        if (rc) error = errno == EEXIST ? EAGAIN : errno;
    }
    if (!error) error = settle_copy(c, false);
    if (!error && e->publication != PUBLISHED) error = EIO;
    return error ? error : confirm_copy(c, n);
}

#include "cp_retry_manifest.h"

static int finish_copy(CopyJournal *c) {
    Journal *j = &c->file;
    if (c->retry) {
        int rc = retry_report(c->retry, c);
        if (rc) return copy_problem(c, c->retry->header.path, rc);
    }
    unsigned long epoch = szpont_tree_epoch();
    Version dir;
    int error = verify(j->path, -1, j->manifest);
    if (!error && RETRY(fversion(j->lock, &dir))) error = errno;
    if (!error && RETRY(szpont_publish_tree(j->path, NULL, &j->manifest, &dir, epoch))) error = errno;
    if (!error && RETRY(fsync(j->lock))) error = errno;
    return copy_problem(c, j->path, error);
}

/* A prepared directory has the source mode, which may be read-only. Reopen
 * only the registered staging inode so its verified children can be removed. */
static int unseal_copy(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    int error = copy_partial(c, n);
    Version parent;
    if (!error) error = copy_bound(e->tmp, *copy_parent(n), &parent);
    if (!error) error = copy_expected(e->tmp, e->copy);
    if (error || !RETRY(access(e->tmp, W_OK | X_OK))) return copy_problem(c, e->tmp, error);
    int fd = RETRY(open(e->tmp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
    if (fd < 0) return copy_problem(c, e->tmp, errno);
    error = verify(NULL, fd, e->copy);
    if (!error) error = copy_log(c, e, CP_UNSEAL, parent);
    if (!error && RETRY(fchmod(fd, 0700))) error = errno;
    error = finish(fd, error);
    if (!error) error = settle_copy(c, true);
    return copy_problem(c, e->tmp, error);
}

static int run_copy(CopyJournal *c, bool cancel) {
    int error = settle_copy(c, cancel || c->cancelling);
    if (error) return error;
    if (cancel && !c->cancelling) {
        error = copy_log(c, &c->nodes[0].e, CP_CANCEL, (Version){0});
        if (error) return error;
    }
    if (c->cancelling) {
        for (unsigned i = 0; i < c->file.count; ++i) {
            CopyNode *n = &c->nodes[i];
            Entry *e = &n->e;
            if (c->nodes[n->root].e.publication != PUBLISHED && S_ISDIR(e->st.st_mode) && e->child &&
                e->copy.filesystem && e->removal != REMOVAL_SYNCED && (error = unseal_copy(c, n))) return error;
        }
        for (unsigned i = c->file.count; i-- > 0;) {
            CopyNode *n = &c->nodes[i];
            Entry *e = &n->e;
            Entry *root = &c->nodes[n->root].e;
            if (root->publication == PUBLISHED) {
                if (root == e && (error = confirm_copy(c, n))) return error;
                continue;
            }
            if (!e->tmp[0] || e->removal == REMOVAL_SYNCED) continue;
            if (!e->owner->copy.filesystem) error = copy_expected(e->tmp, (Version){0});
            else {
                error = copy_partial(c, n);
                if (!error) error = discard_copy_node(c, n);
            }
            if (error) return copy_problem(c, e->tmp, error);
        }
        return finish_copy(c);
    }
    for (unsigned i = 0; i < c->file.count; ++i) {
        CopyNode *n = &c->nodes[i];
        if ((error = copy_partial(c, n))) return error;
    }
    if ((error = check_copy(c))) return error;
    for (unsigned i = 0; i < c->file.count;) {
        CopyNode *n = &c->nodes[i];
        Entry *e = &n->e;
        if (e->skip || !e->tmp[0]) { ++i; continue; }
        c->problem = e->dst;
        error = e->publication == PUBLISHED ? confirm_copy(c, n) : publish_copy(c, n);
        if (error) return error;
        i = n->end;
    }
    error = check_copy(c);
    return error ? error : finish_copy(c);
}

static int close_copy(CopyJournal *c, int error) {
    free(c->retry);
    free(c->nodes);
    return journal_close(&c->file, error);
}

static int journal_copy(Operation *plan, int count, int space_error, RetryManifest *retry, bool explicit_journal) {
    CopyJournal c = { .retry = retry };
    int error = journal_directory(&c.file, true);
    if (!error) error = start_copy(&c, plan, count);
    bool started = !error;
    if (!error) error = (!retry && space_error) ? space_error : load_copy(&c, false);
    if (!error) {
        error = space_error ? space_error : run_copy(&c, false);
        if (retry && error && !retry->current.filesystem && c.confirmed < c.publications) {
            if (c.pending && !verify(c.file.path, -1, c.file.manifest)) settle_copy(&c, false);
            if (!explicit_journal && (error == ENOSPC || error == EACCES) && retry_independent(&c)) {
                int cancel = run_copy(&c, true);
                if (cancel && !retry->current.filesystem) retry_report(retry, &c);
            } else retry_report(retry, &c);
        }
    } else if (retry && !started && (!c.file.path[0] || !absent(c.file.path))) {
        for (int i = 0; i < count; ++i) retry_skips(retry, &plan[i].root, false);
        retry_report(retry, NULL);
    }
    if (error) {
        DisplayPath out;
        fprintf(stderr, "cp: %s: %s\n", display(out, c.problem ? c.problem : "copy journal"), reason(error));
        if (c.file.path[0] && absent(c.file.path) == EAGAIN)
            fprintf(stderr, "cp: pending %s; use cp --resume %s or cp --abort %s\n", c.file.id, c.file.id, c.file.id);
    }
    return close_copy(&c, error);
}

static int open_copy(CopyJournal *c, const char *id, bool list) {
    Journal *j = &c->file;
    int error = journal_path(j, id);
    if (error) return error;
    j->fd = RETRY(open(j->path, (list ? O_RDONLY : O_RDWR) | O_NOFOLLOW | O_NONBLOCK));
    if (j->fd < 0) return errno;
    if (!list) {
        struct stat st;
        if (RETRY(fstat(j->fd, &st))) return errno;
        if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) || st.st_nlink != 1) return EACCES;
        if (RETRY(fsync(j->fd)) || RETRY(fsync(j->lock))) return errno;
    }
    return load_copy(c, list);
}

static int list_copies(Journal *j) {
    DIR *dir = opendir(j->dir);
    if (!dir) return errno;
    int error = 0;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            if (errno == EINTR) continue;
            if (errno) error = errno;
            break;
        }
        if (!valid_id(de->d_name)) continue;
        CopyJournal c = { .file = { .fd = -1, .lock = -1 } };
        strcpy(c.file.dir, j->dir);
        int rc = open_copy(&c, de->d_name, true);
        if (rc) printf("%s\tunreadable or corrupt manifest\n", de->d_name);
        else {
            DisplayPath src, dst;
            Entry *e = &c.nodes[c.nodes[0].e.is_backup].e;
            printf("%s\t%s\t%u/%u confirmed (%u prepared, %u published)\t%s -> %s\n", c.file.id,
                   c.cancelling ? "cancelling" : c.pending ? "unconfirmed" :
                   c.confirmed == c.publications ? "complete" : "pending",
                   c.confirmed, c.publications, c.prepared - c.published, c.published - c.confirmed,
                   display(src, e->src), display(dst, e->dst));
        }
        rc = close_copy(&c, rc);
        if (rc) error = rc;
    }
    if (closedir(dir) && !error) error = errno;
    return error;
}

static int remaining_space(Volume *list, int error) {
    printf("remaining staging space:%s\n", !list && !error ? " 0 bytes, 0 inodes" : "");
    while (list) {
        Volume *next = list->next;
        int rc = check_volume(list);
        if (!error) error = rc;
        free(list);
        list = next;
    }
    if (error) printf("space check: %s\n", reason(error));
    return error;
}

/* Cancellation keeps published copies. A changed input or an unrelated
 * destination is not a reason to forbid cleanup of verified staging names. */
static int check_cancel_entry(CopyJournal *c, CopyNode *n) {
    Entry *e = &n->e;
    CopyNode *root = &c->nodes[n->root];
    if (root->e.publication == PUBLISHED) {
        if (n != root || e->durability == DURABLE) return 0;
        Version now;
        int error = copy_bound(e->dst, *copy_parent(n), &now);
        return error ? error : copy_tree_names(c, n, true);
    }
    if (!e->tmp[0] || e->removal == REMOVAL_SYNCED) return 0;
    if (!e->owner->copy.filesystem) return absent(e->tmp);
    Version now;
    int error = copy_bound(root->e.tmp, *copy_parent(root), &now);
    if (!error) error = copy_bound(e->tmp, *copy_parent(n), &now);
    if (!error && n != root && !same_version(now, *copy_parent(n))) return EAGAIN;
    return error ? error : copy_expected(e->tmp, e->owner->copy);
}

static int inspect_copy(CopyJournal *c) {
    Journal *j = &c->file;
    unsigned long epoch = szpont_tree_epoch();
    printf("cp: %s (%s)\n", j->id, c->cancelling ? "cancelling" : "copy");
    if (c->retry) {
        DisplayPath out;
        printf("retry0: %s (%u records; resolve this journal before reuse)\n",
               display(out, c->retry->header.path), c->retry->header.count);
    }
    /* Resolve an interrupted syscall using the normal reducer, in memory
     * only. A surviving stage can prove cancellation safe even when the
     * intended destination no longer matches the publication intent. */
    int conflict = settle_copy(c, c->cancelling);
    int cancel = conflict && c->pending ? settle_copy(c, true) : conflict;
    if (conflict) printf("publication or staging conflict: %s\n", reason(conflict));
    Volume *list = NULL;
    int space = 0;
    for (unsigned i = 0; i < j->count; ++i) {
        CopyNode *n = &c->nodes[i], *root = &c->nodes[n->root];
        Entry *e = &n->e;
        bool published = root->e.publication == PUBLISHED;
        bool uncertain = c->pending && c->nodes[c->intent.index].root == n->root;
        c->problem = NULL;
        int partial = uncertain ? EAGAIN : copy_partial(c, n);
        int error = partial;
        if (!error && !c->cancelling) error = check_copy_entry(c, i);
        DisplayPath src, dst, problem;
        const char *state = uncertain ? "unconfirmed" : e->skip ? "skipped" :
            published ? (root->e.durability == DURABLE ? "published" : "published (sync pending)") :
            e->removal == REMOVAL_SYNCED ? "discarded" : !e->tmp[0] ? "merge" :
            n->ready ? "pending (staged)" : e->copy.filesystem ? "pending (partial)" : "pending";
        printf("%s%s\t%s -> %s\n", state, e->is_backup ? " backup" : "",
               display(src, e->src), display(dst, e->dst));
        if (error) {
            printf("  conflict: %s: %s\n", display(problem, c->problem ? c->problem : e->tmp), reason(error));
            conflict = error;
        }
        int cleanup = partial ? partial : check_cancel_entry(c, n);
        if (cleanup) {
            if (!error) printf("  cleanup conflict: %s\n", reason(cleanup));
            cancel = cleanup;
        }
        if (!c->cancelling && !published && e->tmp[0] && !n->ready && !e->shared &&
            (!e->copy.filesystem || (S_ISREG(e->st.st_mode) && !n->data))) {
            int rc = remaining_entry(&list, e, &root->e);
            if (rc) space = rc;
        }
    }
    space = remaining_space(list, space);
    if (verify(j->path, -1, j->manifest) || epoch != szpont_tree_epoch()) {
        printf("conflict: state changed during inspection\n");
        conflict = cancel = EAGAIN;
    }
    printf("resume: %s; abort: %s (keeps published copies and backups)\n",
           conflict || space || c->cancelling ? "no" : "yes", cancel ? "no" : "yes");
    return 0;
}

static int copy_recovery(CopyRecovery action, const char *id) {
    opt.name = "cp";
    opt.journal = true;
    CopyJournal c = {0};
    int error = journal_directory(&c.file, false);
    if (action == COPY_LIST) {
        if (!error) error = list_copies(&c.file);
        else if (error == ENOENT) error = 0;
    } else if (!error) {
        opt.inspecting = action == COPY_INSPECT;
        error = open_copy(&c, id, opt.inspecting);
        if (!error) {
            unsigned confirmed = c.confirmed;
            error = opt.inspecting ? inspect_copy(&c) : run_copy(&c, action == COPY_ABORT);
            if (error && !opt.inspecting && c.retry && c.confirmed < c.publications &&
                (confirmed != c.confirmed || !c.retry->current.filesystem)) retry_report(c.retry, &c);
        }
    }
    if (error) {
        DisplayPath out;
        fprintf(stderr, "cp: recovery %s: %s%s%s\n", id ? id : "list", reason(error),
                c.problem ? ": " : "", c.problem ? display(out, c.problem) : "");
    }
    return close_copy(&c, error) ? 1 : 0;
}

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
    }
    else if (e->publication == AMBIGUOUS) {
        state = "publication uncertain; check both paths";
    }
    else if (e->publication == PUBLISHED) {
        state = e->durability == DURABLE ? "copied" : "published; durability not confirmed";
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
    int fd = stream ? STDIN_FILENO : RETRY(open(file, O_RDONLY | (opt.journal ? O_NOFOLLOW | O_NONBLOCK : 0)));
    int error = fd < 0 ? errno : 0;
    if (!error && (opt.journal)) {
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

static int run_transfer(int argc, char **argv, TransferList *list) {
    const char *list_file = NULL;
    const char *retry_file = NULL;
    RetryManifest *retry = NULL;
    const char *source_root = NULL;
    opt.name = "cp";
    int first = 1;
    for (; first < argc && argv[first][0] == '-' && argv[first][1]; ++first) {
        if (!strcmp(argv[first], "--")) { ++first; break; }
        if (!strncmp(argv[first], "--retry0=", 9)) {
            const char *file = argv[first] + 9;
            if (retry_file || !*file || !strcmp(file, "-") || file[strlen(file)-1] == '/' ||
                !strcmp(leaf(file), ".") || !strcmp(leaf(file), "..")) goto usage;
            retry_file = file;
            continue;
        }
        if (!strncmp(argv[first], "--files0-from=", 14)) {
            if (list_file || !argv[first][14]) goto usage;
            list_file = argv[first] + 14;
            continue;
        }
        if (!strncmp(argv[first], "--files0-from-root=", 19)) {
            if (source_root || !argv[first][19]) goto usage;
            source_root = argv[first] + 19;
            continue;
        }
        if (!strcmp(argv[first], "--dry-run")) { opt.dry_run = true; continue; }
        if (!strcmp(argv[first], "--journal")) { opt.journal = true; continue; }
        if (!strcmp(argv[first], "--verify")) { opt.verify = true; continue; }
        if (!strcmp(argv[first], "--parents")) { opt.parents = true; continue; }
        if (!strcmp(argv[first], "--update")) { opt.update = true; continue; }
        if (!strncmp(argv[first], "--sparse=", 9)) {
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
                opt.update = true;
                break;
            case 'b': opt.backup = true; break;
            case 'i': case 'f': case 'n': opt.policy = *p; break;
            default: goto usage;
            }
        }
    }
    if ((source_root || retry_file) && !list_file) goto usage;
    bool explicit_journal = opt.journal;
    if (retry_file && !opt.dry_run) opt.journal = true;
    if (list_file ? argc - first != 1 : argc - first < 2) goto usage;
    if (list_file && !strcmp(list_file, "-") && opt.policy == 'i' && !opt.dry_run) {
        fprintf(stderr, "%s: -i and --files0-from=- cannot share standard input; nothing changed\n", opt.name);
        return 2;
    }
    opt.guarded = opt.parents || list_file;
    opt.mask = umask(0);
    umask(opt.mask);
    const char *target = argv[argc - 1];
    if (source_root) {
        int root_error = absolute(opt.source_root, source_root);
        if (!root_error) root_error = plain_directories(opt.source_root);
        if (!root_error) root_error = directory_version(opt.source_root, &opt.source_root_version);
        if (root_error) {
            fprintf(stderr, "%s: source root '%s': %s; nothing changed\n", opt.name, source_root, reason(root_error));
            return 1;
        }
        opt.rooted_list = true;
        opt.parents = true;
    }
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
    if (!error && retry_file && !opt.dry_run) error = absolute(opt.retry_path, retry_file);
    if (!error && list_file) {
        if (!opt.dry_run && (error = retry_pending(list_file))) {
            fprintf(stderr, "cp: checking pending reports: %s; nothing changed\n", reason(error));
            return 1;
        }
        if (read_list(list, list_file, &count, &manifest)) return 1;
        if (!count && (!retry_file || opt.dry_run)) return 0;
        sources = list->paths;
        if (opt.journal) {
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
        if (retry_file && !opt.dry_run) {
            retry = calloc(1, sizeof(*retry));
            if (retry) retry->header.input = manifest;
            error = retry ? retry_init(retry, retry_file, list, count, journal, list_pathname) : ENOMEM;
            if (error) {
                fprintf(stderr, "cp: retry0 conflict or invalid output: %s; nothing changed\n", reason(error));
                free(retry);
                return 1;
            }
            if (!count) {
                error = retry_report(retry, NULL);
                free(retry);
                return error ? 1 : 0;
            }
        }
    }
    Operation *plan = error ? NULL : calloc(count, sizeof(*plan));
    if (!plan) {
        fprintf(stderr, "%s: planning '%s': %s; nothing changed\n", opt.name, target, reason(error ? error : ENOMEM));
        if (retry) retry_report(retry, NULL);
        free(retry);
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
                if (retry) e->list_number = i + 1;
                if (opt.rooted_list) {
                    Path rooted;
                    strcpy(rooted, opt.source_root);
                    error = components(rooted, sources[i], true);
                    if (!error) error = operand(&plan[i], sources[i], rooted, dst, into, base);
                } else error = operand(&plan[i], sources[i], sources[i], dst, into, base);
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
            /* Only isolate permissions failures after all paths and inode
             * aliases have been checked. Update chains depend on every link. */
            bool isolate = retry && !opt.update && phase >= APPROVE && error == EACCES;
            fprintf(stderr, "%s: planning '%s' -> '%s': %s; %s\n", opt.name,
                    list_file ? display(src, from) : from, list_file ? display(dest, to) : to, reason(error),
                    isolate ? "not started" : "nothing changed");
            if (isolate) {
                retry_skips(retry, e, false);
                conflicts = plan[i].invalid = true;
                continue;
            }
            if (retry && (error == EAGAIN || error == EEXIST || error == EINVAL || error == EISDIR ||
                          error == ENOTDIR || error == ELOOP)) {
                const Entry *failed = opt.failed ? opt.failed : e;
                while (failed && !failed->list_number) failed = failed->parent;
                if (failed) retry->node[failed->list_number - 1] = RETRY_CONFLICT;
            }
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
    if (retry && conflicts) {
        int i = 0;
        while (i < count && plan[i].invalid) ++i;
        if (i == count) { error = EACCES; goto done; }
    }
    error = capacity(plan, count);
    int space_error = 0;
    if (error) {
        const Entry *failed = opt.failed ? opt.failed : &plan[0].root;
        fprintf(stderr, "%s: planning '%s' -> '%s': %s; nothing changed\n", opt.name,
                 failed->src, failed->dst, reason(error));
        if (!opt.journal || opt.dry_run || error != ENOSPC || (retry && !explicit_journal)) goto done;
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
        error = journal_copy(plan, count, space_error, retry, explicit_journal);
        if (!error && conflicts) error = EACCES;
        retry = NULL; /* journal_copy owns the record mapping */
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
            report(&plan[j].root);
        }
        break;
    }
done:
    if (retry) {
        for (int i = 0; i < count; ++i) retry_skips(retry, &plan[i].root, false);
        if (retry_report(retry, NULL)) error = EIO;
        free(retry);
    }
    for (int j = 0; j < count; ++j) {
        release(plan[j].root.child);
        free(plan[j].root.backup);
    }
    free(plan);
    return error ? 1 : 0;
usage:
    fprintf(stderr, "usage: cp --list-pending | --inspect ID | --resume ID | --abort ID\n"
                         "  Add --journal to either copy form to recover the entire approved plan.\n"
                         "  Keep .szpont-cp and copied data on persistent storage for restart recovery.\n"
                         "  The journal uses the account home or an existing absolute XDG_STATE_HOME.\n"
                         "  --abort keeps published copies and backups; only verified staging data is removed.\n");
    fprintf(stderr, "usage: %s [options] --files0-from=FILE [--] existing-directory\n"
                              "  Read up to %d NUL-terminated relative paths (%d bytes total); no '..' or symlink ancestors.\n"
                              "  --files0-from-root=DIR anchors source paths there and preserves their relative hierarchy.\n"
                              "  --retry0=FILE writes unresolved NUL records to a new file and enables recovery.\n"
                              "  Resolve pending journals before reuse; repeat the same root, destination and options.\n"
                              "  FILE=- reads standard input and cannot prompt with -i.\n",
                      opt.name, TRANSFER_LIST_RECORDS, TRANSFER_LIST_BYTES);
    fprintf(stderr, "usage: %s [--dry-run] [-Rrp] [-i|-f|-n] [-b|--backup=numbered]%s [--] source ... destination\n"
                    "  --dry-run previews operations, conflicts and space without writing or prompting.\n"
                    "  -b saves replaced files as name~ or the first free name.~N~;\n"
                    "  --backup=numbered always uses name.~N~. Skipped files have no backup.\n",
            opt.name, " [--parents] [-u|--update] [--verify] [--sparse=auto|always|never]");
    fprintf(stderr, "  --parents keeps source paths below an existing directory; no '..' or symlink ancestors.\n"
                               "  -u, --update copies missing files and replaces regular files only if the source is newer.\n"
                               "  --verify syncs and compares staged data, directory entries and links before publication.\n");
    return 2;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--list-pending")) return copy_recovery(COPY_LIST, NULL);
    if (argc == 3 && !strcmp(argv[1], "--inspect")) return copy_recovery(COPY_INSPECT, argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--resume")) return copy_recovery(COPY_RESUME, argv[2]);
    if (argc == 3 && (!strcmp(argv[1], "--abort") || !strcmp(argv[1], "--cancel")))
        return copy_recovery(COPY_ABORT, argv[2]);
    static TransferList list;
    return run_transfer(argc, argv, &list);
}
