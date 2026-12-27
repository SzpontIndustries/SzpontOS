/*
 * SzpontOS libc - component-wise pathname expansion
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <glob.h>
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

struct paths {
    char **items;
    size_t count, capacity;
};

struct options {
    int flags, match_flags;
    int (*error)(const char *, int);
};

static void clear(struct paths *paths) {
    for (size_t i = 0; i < paths->count; ++i) free(paths->items[i]);
    free(paths->items);
    *paths = (struct paths){0};
}

/* Take ownership even when growing the vector fails. */
static int push(struct paths *paths, char *name) {
    if (!name) return GLOB_NOSPACE;
    if (paths->count == paths->capacity) {
        size_t cap = paths->capacity ? paths->capacity * 2 : 8;
        char **items = cap <= SIZE_MAX / sizeof(char *)
                       ? realloc(paths->items, cap * sizeof(char *)) : NULL;
        if (!items) {
            free(name);
            return GLOB_NOSPACE;
        }
        paths->capacity = cap;
        paths->items = items;
    }
    paths->items[paths->count++] = name;
    return 0;
}

static int report(const struct options *opt, const char *path, int error) {
    int stop = opt->error && opt->error(path, error);
    errno = error;
    if (error == ENOMEM) return GLOB_NOSPACE;
    return stop || (opt->flags & GLOB_ERR) ? GLOB_ABORTED : 0;
}

static int candidate(const struct options *opt, struct paths *out, const char *base,
                     const char *name, bool scanned, bool more, bool trailing) {
    size_t a = strlen(base), b = strlen(name);
    if (b > SIZE_MAX - 3 || a > SIZE_MAX - 3 - b) return GLOB_NOSPACE;
    char *path = malloc(a + b + 3); /* separator, optional mark, NUL */
    if (!path) return GLOB_NOSPACE;
    memcpy(path, base, a);
    if (a && base[a-1] != '/') path[a++] = '/';
    memcpy(path + a, name, b + 1);

    /* Literal prefixes need only search permission. Let the eventual
     * opendir report errors on the complete directory, including ENOENT. */
    if (more && !scanned) return push(out, path);
    bool require_dir = more || trailing || (opt->flags & GLOB_ONLYDIR);
    bool mark = trailing || (opt->flags & GLOB_MARK);
    if (require_dir || mark || !scanned) {
        struct stat st;
        int status = (require_dir || mark) ? stat(path, &st) : lstat(path, &st);
        /* A dangling symlink is still a match, but never a directory. */
        if (status && !require_dir && mark && (errno == ENOENT || errno == ELOOP))
            status = lstat(path, &st);
        if (status) {
            int error = errno;
            int rc = (error == ENOENT || error == ENOTDIR || error == ELOOP)
                     ? 0 : report(opt, path, error);
            free(path);
            return rc;
        }
        if (require_dir && !S_ISDIR(st.st_mode)) {
            free(path);
            return 0;
        }
        if (!more && mark && S_ISDIR(st.st_mode) && path[a+b-1] != '/') {
            path[a+b] = '/';
            path[a+b+1] = 0;
        }
    }
    return push(out, path);
}

static int scan(const struct options *opt, struct paths *out, const char *base,
                const char *pattern, bool more, bool trailing) {
    const char *dir = *base ? base : ".";
    DIR *stream = opendir(dir);
    if (!stream) return report(opt, dir, errno);
    int rc = 0;
    while (!rc) {
        errno = 0;
        struct dirent *entry = readdir(stream);
        if (!entry) {
            if (errno) rc = report(opt, dir, errno);
            break;
        }
        const char *name = entry->d_name;
        if (more && (!strcmp(name, ".") || !strcmp(name, ".."))) continue;
        if (!fnmatch(pattern, name, opt->match_flags))
            rc = candidate(opt, out, base, name, true, more, trailing);
    }
    int saved = errno;
    if (closedir(stream) && !rc) return report(opt, dir, errno);
    errno = saved;
    return rc;
}

static size_t separator(const char *p, bool escape) {
    if (*p == '/') return 1;
    return escape && p[0] == '\\' && p[1] == '/' ? 2 : 0;
}

static int expand(const char *pattern, struct options *opt, struct paths *matches) {
    if (!*pattern) return 0;
    bool escape = !(opt->flags & GLOB_NOESCAPE);
    const char *p = pattern;
    size_t sep;
    while ((sep = separator(p, escape))) p += sep;
    if (!*p) return push(matches, strdup("/"));

    char *part = malloc(strlen(p) + 1);
    if (!part) return GLOB_NOSPACE;
    struct paths bases = {0};
    int rc = push(&bases, strdup(p == pattern ? "" : "/"));
    while (!rc && bases.count && *p) {
        bool magic = false;
        char *end = part;
        while (*p && !separator(p, escape)) {
            if (escape && *p == '\\') {
                if (!p[1]) goto done; /* incomplete escape cannot match */
                *end++ = *p++;
            } else if (*p == '*' || *p == '?' || *p == '[') {
                magic = true;
            }
            *end++ = *p++;
        }
        *end = 0;
        if (magic) {
            opt->flags |= GLOB_MAGCHAR;
        } else if (escape) {
            end = part;
            for (char *q = part; *q; ++q) {
                if (*q == '\\') ++q;
                *end++ = *q;
            }
            *end = 0;
        }
        bool slash = *p != 0;
        while ((sep = separator(p, escape))) p += sep;
        bool more = *p != 0;
        struct paths next = {0};
        struct paths *out = more ? &next : matches;
        for (size_t i = 0; !rc && i < bases.count; ++i) {
            const char *base = bases.items[i];
            rc = magic ? scan(opt, out, base, part, more, slash && !more)
                       : candidate(opt, out, base, part, false, more, slash && !more);
        }
        clear(&bases);
        bases = next;
    }
done:
    clear(&bases);
    free(part);
    return rc;
}

/* libc qsort needs scratch storage and cannot report an allocation failure.
 * Heap-sort only the new batch, in place, before publishing it. */
static void sift_down(char **v, size_t root, size_t n) {
    char *item = v[root];
    while (root < n / 2) {
        size_t child = 2 * root + 1;
        if (child + 1 < n && strcoll(v[child], v[child + 1]) < 0) ++child;
        if (strcoll(item, v[child]) >= 0) break;
        v[root] = v[child];
        root = child;
    }
    v[root] = item;
}

static void sort_paths(char **v, size_t n) {
    for (size_t i = n / 2; i > 0; --i) sift_down(v, i - 1, n);
    while (n > 1) {
        char *largest = v[0];
        v[0] = v[--n];
        v[n] = largest;
        sift_down(v, 0, n);
    }
}

static int append(glob_t *result, struct paths *matches) {
    size_t limit = (SIZE_MAX / 2) / sizeof(char *) - 1;
    if (result->gl_offs > limit || result->gl_pathc > limit - result->gl_offs)
        return GLOB_NOSPACE;
    size_t start = result->gl_offs + result->gl_pathc;
    if (matches->count > limit - start) return GLOB_NOSPACE;
    size_t end = start + matches->count;
    char **v = realloc(result->gl_pathv, (end + 1) * sizeof(char *));
    if (!v) return GLOB_NOSPACE;
    if (!result->gl_pathc) memset(v, 0, start * sizeof(char *));
    memcpy(v + start, matches->items, matches->count * sizeof(char *));
    v[end] = NULL;
    result->gl_pathv = v;
    result->gl_pathc += matches->count;
    matches->count = 0;
    return 0;
}

int glob(const char *pattern, int flags, int (*errfunc)(const char *, int), glob_t *result) {
    if (!pattern || !result) {
        errno = EINVAL;
        return GLOB_ABORTED;
    }
    if (!(flags & GLOB_APPEND)) {
        result->gl_pathc = 0;
        result->gl_pathv = NULL;
        if (!(flags & GLOB_DOOFS)) result->gl_offs = 0;
    }
    struct options opt = {flags, FNM_PATHNAME, errfunc};
    if (!(flags & GLOB_PERIOD)) opt.match_flags |= FNM_PERIOD;
    if (flags & GLOB_NOESCAPE) opt.match_flags |= FNM_NOESCAPE;
    struct paths matches = {0};
    int rc = expand(pattern, &opt, &matches);
    int saved = errno;
    if (!rc && !matches.count)
        rc = (flags & GLOB_NOCHECK) ? push(&matches, strdup(pattern)) : GLOB_NOMATCH;
    if (matches.count) {
        if (!(flags & GLOB_NOSORT)) sort_paths(matches.items, matches.count);
        if (append(result, &matches)) rc = GLOB_NOSPACE;
    }
    clear(&matches);
    result->gl_flags = opt.flags;
    errno = rc == GLOB_NOSPACE ? ENOMEM : saved;
    return rc;
}

void globfree(glob_t *result) {
    if (!result) return;
    for (size_t i = 0; i < result->gl_pathc; ++i)
        free(result->gl_pathv[result->gl_offs + i]);
    free(result->gl_pathv);
    result->gl_pathv = NULL;
    result->gl_pathc = 0;
}
