/* (C) Copyright by Szpont Industries. All rights reserved. */
#ifndef LINK_PATHS_H
#define LINK_PATHS_H

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum path_mode { RAW, LAST_MISSING, EXISTING, MISSING };

static int path_error(int error) {
    errno = error;
    return -1;
}

static int link_text(const char *path, const struct stat *st, char *out) {
    if (!S_ISLNK(st->st_mode)) return path_error(EINVAL);
    ssize_t n = readlink(path, out, PATH_MAX);
    if (n < 0) return -1;
    if (n >= PATH_MAX || n < st->st_size) return path_error(ENAMETOOLONG);
    if (!n) return path_error(ENOENT);
    out[n] = 0;
    return 0;
}

/* Expand a link before processing the next component, especially '..'.
 * Keep separators in the pending suffix so a final slash requires a directory. */
static int resolve_path(const char *path, enum path_mode mode, char out[PATH_MAX]) {
    struct stat st;
    if (!*path) return path_error(ENOENT);
    if (strlen(path) >= PATH_MAX) return path_error(ENAMETOOLONG);
    if (mode == RAW) {
        if (lstat(path, &st)) return -1;
        return link_text(path, &st, out);
    }

    char pending[PATH_MAX], text[PATH_MAX];
    strcpy(pending, path);
    if (*path == '/') strcpy(out, "/");
    else if (!getcwd(out, PATH_MAX)) return -1;
    const char *p = pending;
    unsigned hops = 0;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') ++p;
        size_t n = p - start;
        if (n == 1 && *start == '.') continue;
        if (n == 2 && !memcmp(start, "..", 2)) {
            char *slash = strrchr(out, '/');
            if (!slash) return path_error(ENOENT);
            slash[slash == out] = 0;
            continue;
        }
        size_t parent = strlen(out), pos = parent + (parent > 1);
        if (n > NAME_MAX || pos + n >= PATH_MAX) return path_error(ENAMETOOLONG);
        if (parent > 1) out[parent] = '/';
        memcpy(out + pos, start, n);
        out[pos + n] = 0;
        if (lstat(out, &st)) {
            if (mode == MISSING && (errno == ENOENT || errno == ENOTDIR)) continue;
            if (mode == LAST_MISSING && errno == ENOENT && !p[strspn(p, "/")]) continue;
            return -1;
        }
        if (S_ISLNK(st.st_mode)) {
            if (++hops > 40) return path_error(ELOOP);
            if (link_text(out, &st, text)) return -1;
            size_t len = strlen(text), tail = strlen(p);
            if (len + tail >= PATH_MAX) return path_error(ENAMETOOLONG);
            memmove(pending + len, p, tail + 1);
            memcpy(pending, text, len);
            out[*text == '/' ? 1 : parent] = 0;
            p = pending;
        } else if (*p && mode != MISSING && !S_ISDIR(st.st_mode)) return path_error(ENOTDIR);
    }
    return 0;
}
#endif
