/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <stdio.h>
#include <stdbool.h>
#include <fcntl.h>
#include <stdlib.h>
#include "link_paths.h"

static bool symbolic, force, relative, no_deref, exact;

static int join(char *out, const char *dir, const char *name, size_t n) {
    size_t len = strlen(dir);
    bool sep = len && dir[len - 1] != '/';
    if (len + sep + n >= PATH_MAX) return path_error(ENAMETOOLONG);
    memcpy(out, dir, len);
    if (sep) out[len++] = '/';
    memcpy(out + len, name, n);
    out[len + n] = 0;
    return 0;
}

static int relative_text(const char *source, const char *dir, char *out) {
    char absolute[PATH_MAX], parent[PATH_MAX];
    if (resolve_path(source, MISSING, absolute) || resolve_path(dir, EXISTING, parent)) return -1;
    const char *a = absolute + 1, *b = parent + 1;
    while (*a && *b) {
        size_t n = strcspn(a, "/");
        if (n != strcspn(b, "/") || memcmp(a, b, n)) break;
        a += n;
        b += n;
        if (*a) ++a;
        if (*b) ++b;
    }
    size_t used = 0;
    while (*b) {
        if (used + 3 >= PATH_MAX) return path_error(ENAMETOOLONG);
        memcpy(out + used, "../", 3);
        used += 3;
        b += strcspn(b, "/");
        if (*b) ++b;
    }
    if (!*a && used) --used;
    else if (!*a) a = ".";
    if (used + strlen(a) >= PATH_MAX) return path_error(ENAMETOOLONG);
    strcpy(out + used, a);
    return 0;
}

static bool same(file_version_t a, file_version_t b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

#include "ln_backup.h"
#include "ln_collection.h"

/* The parent spelling includes its final slash, so even a directory symlink
 * is followed. Keep the original destination version through publication. */
static int replace(const char *source, const char *dest, const char *dir,
                   unsigned long epoch, const struct stat *st) {
    file_version_t parent, old, staged;
    if (szpont_lversion(dir, &parent) || szpont_lversion(dest, &old)) return -1;
    char resolved[PATH_MAX];
    if (!symbolic) {
        if (resolve_path(source, EXISTING, resolved) || szpont_lversion(resolved, &staged)) return -1;
        if (same(staged, old)) return path_error(EINVAL);
    } else if (S_ISREG(st->st_mode)) {
        /* Do not turn the document itself into a circular reference. */
        char path[PATH_MAX];
        file_version_t referent;
        if (!relative && !szpont_lversion(source, &referent) && same(referent, old)) return path_error(EINVAL);
        if (*source != '/' && join(path, dir, source, strlen(source))) return -1;
        if (resolve_path(*source == '/' ? source : path, MISSING, resolved)) return -1;
        if (!szpont_lversion(resolved, &referent) && same(referent, old)) return path_error(EINVAL);
    }
    char tmp[PATH_MAX], saved[PATH_MAX];
    if (backup && backup_name(dest, saved)) return -1;
    if (!epoch || epoch != szpont_tree_epoch()) return path_error(EAGAIN);
    if (stage_link(dir, symbolic ? source : resolved, backup ? saved : NULL, tmp, &staged)) return -1;

    /* Both filesystems advance the parent once for insertion, and the
     * source once for an increased link count. Never adopt a replacement
     * found by looking up the temporary name after creation. */
    ++parent.changes;
    if (backup) return backed_replace(dir, parent, dest, old, st, saved, tmp, staged);
    return publish(dir, parent, tmp, staged, dest, &old, szpont_tree_epoch(), -1);
}

static int make_link(const char *source, const char *dest, unsigned long epoch, file_version_t *folder) {
    if (!*source || !*dest) return path_error(ENOENT);
    if (strlen(source) >= PATH_MAX || strlen(dest) >= PATH_MAX) return path_error(ENAMETOOLONG);
    const char *slash = strrchr(dest, '/');
    char dir[PATH_MAX] = "./", text[PATH_MAX];
    if (slash) {
        if (!slash[1]) return path_error(EISDIR);
        size_t len = slash - dest + 1;
        memcpy(dir, dest, len);
        dir[len] = 0;
    }
    if (folder) {
        file_version_t now;
        if (szpont_lversion(dir, &now)) return -1;
        if (folder->filesystem && !same(now, *folder)) return path_error(EAGAIN);
        *folder = now;
    }
    if (relative) {
        if (relative_text(source, dir, text)) return -1;
        source = text;
    }
    if (force) {
        struct stat st;
        if (!lstat(dest, &st)) {
            if (S_ISDIR(st.st_mode)) return path_error(EISDIR);
            if (!S_ISLNK(st.st_mode) && !S_ISREG(st.st_mode)) return path_error(EINVAL);
            return replace(source, dest, dir, epoch, &st);
        }
        if (errno != ENOENT) return -1;
        if (epoch != szpont_tree_epoch()) return path_error(EAGAIN);
    }
    /* Creation is exclusive. Never reinterpret EEXIST as consent to replace. */
    return symbolic ? symlink(source, dest) : link(source, dest);
}

int main(int argc, char **argv) {
    int i = 1, failed = 0;
    const char *directory = NULL, *files = NULL;
    bool preview = false;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; ++i) {
        if (!strcmp(argv[i], "--")) { ++i; break; }
        if (!strcmp(argv[i], "--dry-run")) { preview = true; continue; }
        if (!strncmp(argv[i], "--files0-from=", 14)) {
            if (files || !argv[i][14]) goto usage;
            files = argv[i] + 14;
            continue;
        }
        if (!strncmp(argv[i], "--target-directory=", 19)) {
            if (directory || !argv[i][19]) goto usage;
            directory = argv[i] + 19;
            continue;
        }
        if (!strcmp(argv[i], "--relative")) { relative = true; continue; }
        if (!strcmp(argv[i], "--backup") || !strcmp(argv[i], "--backup=simple") ||
            !strcmp(argv[i], "--backup=numbered")) {
            backup = true;
            numbered = !strcmp(argv[i], "--backup=numbered");
            continue;
        }
        if (!strcmp(argv[i], "--suffix")) {
            if (++i == argc) goto usage;
            suffix = argv[i];
            continue;
        }
        if (!strncmp(argv[i], "--suffix=", 9)) { suffix = argv[i] + 9; continue; }
        if (!strcmp(argv[i], "-t") || !strcmp(argv[i], "--target-directory")) {
            if (directory || ++i == argc) goto usage;
            directory = argv[i];
            continue;
        }
        for (const char *p = argv[i] + 1; *p; ++p) {
            if (*p == 's') symbolic = true;
            else if (*p == 'b') backup = true;
            else if (*p == 'f') force = true;
            else if (*p == 'n') no_deref = true;
            else if (*p == 'T') exact = true;
            else if (*p == 'r') relative = true;
            else goto usage;
        }
    }
    if (!*suffix || strchr(suffix, '/') || (files ? (!directory || i != argc) : i == argc) || (relative && !symbolic) ||
        (exact && (directory || argc - i != 2))) goto usage;
    if (backup) force = true;
    if (!directory && argc - i == 1) directory = ".";
    const char *dest = directory ? directory : argv[--argc];
    unsigned long epoch = force ? szpont_tree_epoch() : 0;
    struct stat st;
    if (!exact) {
        int rc = (no_deref && !directory) ? lstat(dest, &st) : stat(dest, &st);
        if (!rc && S_ISDIR(st.st_mode)) directory = dest;
        else if (directory || argc - i > 1 || (rc && errno != ENOENT)) {
            fprintf(stderr, "ln: %s: %s\n", dest, strerror(rc ? errno : ENOTDIR));
            return 1;
        }
    }
    if (files || preview) return collection(files, directory, dest, argv + i, argc - i, preview);
    file_version_t folder = {0};
    if (backup && directory) {
        batch = argv + i;
        batch_count = argc - i;
    }
    for (; i < argc; ++i) {
        char path[PATH_MAX];
        const char *source = argv[i], *name = dest;
        int rc = 0;
        if (directory) {
            size_t len;
            const char *base = source_name(source, &len);
            if (!len) rc = path_error(EINVAL);
            else rc = join(path, directory, base, len);
            if (!rc) name = path;
        }
        if (rc || make_link(source, name, epoch, batch_count > 1 ? &folder : NULL)) {
            fprintf(stderr, "ln: %s -> %s: %s\n", name, source, strerror(errno));
            failed = 1;
        }
        if (force) epoch = szpont_tree_epoch();
    }
    return failed;
usage:
    fprintf(stderr, "usage: ln [-sfbnrT] [OPTIONS] [--] TARGET [LINK_NAME]\n"
                    "       ln [-sfbnr] [OPTIONS] [-t DIRECTORY] [--] TARGET... [DIRECTORY]\n"
                    "       ln [-sfbnr] [OPTIONS] --files0-from=FILE -t DIRECTORY\n"
                    "  --files0-from=FILE  NUL-terminated source paths (- for stdin); -s uses absolute paths\n"
                    "  -sr, -s --relative  make portable links relative to DIRECTORY\n"
                    "  --dry-run  validate and print the plan without creating links or backups\n"
                    "  -b, --backup[=simple|numbered]  save the previous entry before replacing it\n"
                    "  --suffix=TEXT  simple backup suffix (default ~); collisions use .~N~\n");
    return 2;
}
