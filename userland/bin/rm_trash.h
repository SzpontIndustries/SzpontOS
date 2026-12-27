/* SzpontOS - private Szponter Trash support for rm */
#ifndef RM_TRASH_H
#define RM_TRASH_H

#include <pwd.h>
#include <time.h>

typedef struct {
    char volume[PATH_CAP], shared[PATH_CAP];
    entry_t root, files, info;
} trash_t;

static void parent_path(char *path) {
    char *slash = strrchr(path, '/');
    if (slash == path) ++slash;
    *slash = '\0';
}

/* Szponter rejects empty and dot components when restoring. Only normalize
 * operands after rm has checked every original prefix without following links. */
static void normalize(char *path) {
    char input[PATH_CAP];
    strcpy(input, path);
    strcpy(path, "/");
    char *save = NULL;
    for (char *p = strtok_r(input, "/", &save); p; p = strtok_r(NULL, "/", &save)) {
        if (!strcmp(p, "..")) parent_path(path);
        else if (strcmp(p, ".")) {
            if (path[1]) strcat(path, "/");
            strcat(path, p);
        }
    }
}

static bool inside(const char *path, const char *root) {
    size_t n = strlen(root);
    return !strncmp(path, root, n) && (!path[n] || path[n] == '/');
}

static bool reserved(const char *path) {
    for (const char *p = path; (p = strstr(p, "/.Trash")); ) {
        p += 7;
        if (*p == '-' && p[1] >= '0' && p[1] <= '9') {
            ++p;
            while (*p >= '0' && *p <= '9') ++p;
        }
        if (!*p || *p == '/') return true;
    }
    return false;
}

static int join_path(char *out, const char *base, const char *name) {
    int n = snprintf(out, PATH_CAP, "%s/%s", base[1] ? base : "", name);
    return n < 0 || n >= PATH_CAP || !fits(out) ? ENAMETOOLONG : 0;
}

/* Probe the deepest existing ancestor of the data directory. During setup,
 * count our own mkdir in the source parent, never refresh its snapshot. */
static int walk_directory(entry_t *dir, const char *private_root, entry_t *source_parent) {
    char prefix[PATH_CAP] = "/";
    for (const char *p = dir->path + 1; *p;) {
        const char *end = strchr(p, '/');
        if (!end) end = p + strlen(p);
        size_t len = end - dir->path;
        bool adjacent = source_parent && !strcmp(prefix, source_parent->path);
        memcpy(prefix, dir->path, len);
        prefix[len] = 0;
        struct stat st;
        if (lstat(prefix, &st)) {
            if (errno != ENOENT) return errno;
            if (!private_root) {
                parent_path(prefix);
                break;
            }
            if (!source_parent) return ENOENT;
            if (!mkdir(prefix, 0700)) {
                if (adjacent) ++source_parent->version.changes;
            } else if (errno != EEXIST) return errno;
            if (lstat(prefix, &st)) return errno;
        }
        if (!S_ISDIR(st.st_mode)) return S_ISLNK(st.st_mode) ? ELOOP : ENOTDIR;
        if (private_root && inside(prefix, private_root) &&
            (st.st_uid != geteuid() || (st.st_mode & 0777) != 0700)) return EACCES;
        p = *end ? end + 1 : end;
    }
    file_version_t version;
    if (szpont_lversion(prefix, &version)) return errno;
    if (private_root && !source_parent) return same(&version, &dir->version) ? 0 : EAGAIN;
    dir->version = version;
    return 0;
}

static int check_shared(const trash_t *t, unsigned long fs) {
    if (!*t->shared) return 0;
    int error = check_prefixes(t->shared);
    if (error) return error;
    struct stat st;
    file_version_t version;
    if (lstat(t->shared, &st) || szpont_lversion(t->shared, &version)) return errno;
    if (version.filesystem != fs) return EXDEV;
    if (!S_ISDIR(st.st_mode) || !(st.st_mode & S_ISVTX) || (st.st_uid && st.st_uid != geteuid()))
        return EACCES;
    return 0;
}

static int open_trash(trash_t *t, entry_t *src) {
    int error = join_path(t->files.path, t->root.path, "files");
    if (!error) error = join_path(t->info.path, t->root.path, "info");
    if (!error) error = check_shared(t, src->version.filesystem);
    /* Snapshot root last: creation of files and info changes its version. */
    entry_t *dirs[] = {&t->files, &t->info, &t->root};
    for (int i = 0; !error && i < 3; ++i) {
        error = walk_directory(dirs[i], t->root.path, src->parent);
        if (!error && dirs[i]->version.filesystem != src->version.filesystem) error = EXDEV;
    }
    return error;
}

static int select_trash(trash_t *t, entry_t *src) {
    entry_t data = {0};
    const char *base = getenv("XDG_DATA_HOME");
    bool xdg = base && *base == '/';
    if (!xdg) {
        base = getenv("HOME");
        if (!base || *base != '/') {
            struct passwd *pw = getpwuid(getuid());
            base = pw && pw->pw_dir && *pw->pw_dir == '/' ? pw->pw_dir : "/";
        }
    }
    if (strlen(base) >= PATH_CAP) return ENAMETOOLONG;
    char home[PATH_CAP];
    strcpy(home, base);
    normalize(home);
    if (xdg) strcpy(data.path, home);
    else if (join_path(data.path, home, ".local/share")) return ENAMETOOLONG;
    if (join_path(t->root.path, data.path, "Trash")) return ENAMETOOLONG;
    if (reserved(src->path) || inside(src->path, t->root.path) || inside(t->root.path, src->path))
        return EINVAL;
    unsigned long fs = src->version.filesystem;
    int error = walk_directory(&data, NULL, NULL);
    if (!error && data.version.filesystem == fs) return open_trash(t, src);
    if (error && error != ENOTSUP) return error;

    strcpy(t->volume, src->parent->path);
    while (t->volume[1]) {
        char parent[PATH_CAP];
        strcpy(parent, t->volume);
        parent_path(parent);
        file_version_t v;
        if (szpont_lversion(parent, &v)) {
            if (errno == ENOTSUP) break;
            return errno;
        }
        if (v.filesystem != fs) break;
        strcpy(t->volume, parent);
    }
    char name[32];
    snprintf(name, sizeof(name), "%u", (unsigned)geteuid());
    error = join_path(t->shared, t->volume, ".Trash");
    if (!error) error = join_path(t->root.path, t->shared, name);
    if (!error) error = open_trash(t, src);
    if (!error || error == EIO || error == EROFS || error == ENOSPC) return error;
    t->shared[0] = 0;
    snprintf(name, sizeof(name), ".Trash-%u", (unsigned)geteuid());
    error = join_path(t->root.path, t->volume, name);
    return error ? error : open_trash(t, src);
}

static int trash_record(const char *path, char *data, size_t cap) {
    time_t now = time(NULL);
    struct tm local;
    char date[32];
    if (now == (time_t)-1 || !localtime_r(&now, &local) ||
        strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &local) != 19) return EIO;
    static const char hex[] = "0123456789ABCDEF";
    char encoded[PATH_CAP * 3], *out = encoded;
    while (*path) {
        unsigned char c = *path++;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || strchr("/-._~", c)) *out++ = c;
        else {
            *out++ = '%';
            *out++ = hex[c >> 4];
            *out++ = hex[c & 15];
        }
    }
    *out = 0;
    int n = snprintf(data, cap, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", encoded, date);
    return n < 0 || (size_t)n >= cap ? EIO : 0;
}

static int reserve_info(trash_t *t, const char *name, char *dst, entry_t *record, int *fd) {
    const char ext[] = ".trashinfo";
    size_t room = PATH_CAP - strlen(t->info.path) - 1;
    if (room > NAME_CAP) room = NAME_CAP;
    if (room <= sizeof(ext)) return ENAMETOOLONG;
    room -= sizeof(ext);
    for (unsigned i = 0; i < 10000; ++i) {
        char leaf[NAME_CAP], suffix[16] = "";
        if (i) snprintf(suffix, sizeof(suffix), ".%u", i);
        if (strlen(suffix) >= room) break;
        size_t len = strlen(name);
        if (len > room - strlen(suffix)) len = room - strlen(suffix);
        while (len && (name[len] & 0xc0) == 0x80) --len;
        memcpy(leaf, name, len);
        strcpy(leaf + len, suffix);
        if (!*leaf || dot(leaf)) continue;
        int error = join_path(dst, t->files.path, leaf);
        strcat(leaf, ext);
        if (!error) error = join_path(record->path, t->info.path, leaf);
        if (error) return error;
        struct stat st;
        if (!lstat(dst, &st)) continue;
        if (errno != ENOENT) return errno;
        *fd = open(record->path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (*fd >= 0) {
            ++t->info.version.changes;
            return 0;
        }
        if (errno != EEXIST && errno != ELOOP) return errno;
    }
    return EEXIST;
}

static int write_info(int fd, entry_t *record, trash_t *t, const char *data) {
    struct stat st;
    file_version_t v;
    if (fversion(fd, &v) || fstat(fd, &st)) return errno;
    if (v.changes || v.filesystem != t->info.version.filesystem || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077)) return EAGAIN;
    record->version = v;
    if (!(st.st_mode & 0400)) return EACCES;
    int error = walk_directory(&t->info, t->root.path, NULL);
    if (!error) error = verify(record);
    if (error) return error;
    size_t left = strlen(data);
    while (left) {
        ssize_t n = write(fd, data, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EIO;
        ++record->version.changes;
        data += n;
        left -= n;
    }
    if (fsync(fd) || fversion(fd, &v)) return errno;
    return same(&v, &record->version) ? verify(record) : EAGAIN;
}

static int pin_directory(const entry_t *dir, int *fd) {
    *fd = open(dir->path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (*fd < 0) return errno;
    file_version_t v;
    if (fversion(*fd, &v)) return errno;
    return same(&v, &dir->version) ? 0 : EAGAIN;
}

static int publish_trash(entry_t *src, trash_t *t, entry_t *record, const char *dst, bool *retain) {
    for (int i = 0; i < 8; ++i) {
        unsigned long epoch = szpont_tree_epoch();
        if (!epoch) return EOPNOTSUPP;
        int error = verify_chain(src);
        if (!error) error = check_shared(t, src->version.filesystem);
        if (!error) error = walk_directory(&t->files, t->root.path, NULL);
        if (!error) error = walk_directory(&t->info, t->root.path, NULL);
        if (!error) error = verify(&t->root);
        if (!error) error = verify(record);
        if (error) return error;
        if (!szpont_publish_tree(src->path, dst, &src->version, &t->files.version, epoch)) {
            *retain = true;
            return 0;
        }
        error = errno;
        if (error == EAGAIN && epoch != szpont_tree_epoch()) continue;
        /* An I/O failure can be reported after the rename. */
        *retain = error == EIO || error == EINTR || error == ENOTRECOVERABLE || verify(src);
        return error;
    }
    return EAGAIN;
}

/* Only release our own reservation while its payload is still absent. */
static bool discard_info(entry_t *record, const char *dst) {
    for (int i = 0; record->version.filesystem && i < 8; ++i) {
        unsigned long epoch = szpont_tree_epoch();
        struct stat st;
        if (!epoch || !lstat(dst, &st) || errno != ENOENT) break;
        if (!szpont_publish_tree(record->path, NULL, &record->version, NULL, epoch)) return true;
        if (errno != EAGAIN || epoch == szpont_tree_epoch()) break;
    }
    return false;
}

static int trash_operand(entry_t *src) {
    normalize(src->path);
    normalize(src->parent->path);
    int error = verify_chain(src);
    if (error) return report("inspect", src->path, error);
    int answer = confirm("move to Trash", src->path);
    if (answer <= 0) return answer;

    trash_t t = {0};
    error = select_trash(&t, src);
    if (error) return report("select Trash for", src->path, error);
    const char *original = src->path;
    if (*t.volume) original += t.volume[1] ? strlen(t.volume) + 1 : 1;
    char data[PATH_CAP * 3 + 80], dst[PATH_CAP];
    entry_t record = {0};
    int fd = -1, info = -1, from = -1, to = -1;
    error = trash_record(original, data, sizeof(data));
    if (!error) error = reserve_info(&t, strrchr(src->path, '/') + 1, dst, &record, &fd);
    if (error) return report("reserve Trash entry for", src->path, error);

    error = write_info(fd, &record, &t, data);
    if (close(fd) && !error) error = errno;
    if (!error) error = pin_directory(&t.info, &info);
    if (!error && fsync(info)) error = errno;
    if (info >= 0 && close(info) && !error) error = errno;
    if (!error) error = pin_directory(src->parent, &from);
    if (!error) error = pin_directory(&t.files, &to);
    bool retain = false;
    if (!error) error = publish_trash(src, &t, &record, dst, &retain);
    bool published = !error;
    if (retain) {
        if (fsync(to) && !error) error = errno;
        if (fsync(from) && !error) error = errno;
    } else if (!discard_info(&record, dst)) {
        fprintf(stderr, "rm: check retained Trash metadata '%s'\n", record.path);
    }
    if (to >= 0 && close(to) && !error) error = errno;
    if (from >= 0 && close(from) && !error) error = errno;
    if (error) {
        if (retain) fprintf(stderr, "rm: check '%s' and recovery record '%s'\n", dst, record.path);
        return report(published ? "confirm durability of Trash move for" : "move to Trash", src->path, error);
    }
    if (verbose && printf("moved '%s' to Trash: '%s'\n", src->path, dst) < 0)
        return report("write result for", src->path, EIO);
    return 0;
}

#endif
