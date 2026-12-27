/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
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

struct options {
    enum path_mode mode;
    bool check, zero, broken;
};

static const char *failure_status(int error) {
    switch (error) {
    case ENOENT: case ENOTDIR: return "missing";
    case ELOOP: return "loop";
    case EACCES: case EPERM: return "inaccessible";
    default: return "error";
    }
}

/* A negative return means the output stream failed; stop consuming input. */
static int emit(const char *status, const char *path, bool zero) {
    if ((status && fprintf(stdout, "%s\t", status) < 0) ||
        fputs(path, stdout) < 0 || fputc(zero ? '\0' : '\n', stdout) < 0 ||
        fflush(stdout) || ferror(stdout)) {
        fprintf(stderr, "readlink: %s: output error\n", path);
        return -1;
    }
    return 0;
}

static int process_path(const char *path, const struct options *opt) {
    char result[PATH_MAX];
    if (!opt->check) {
        if (!resolve_path(path, opt->mode, result)) return emit(NULL, result, opt->zero);
        fprintf(stderr, "readlink: %s: %s\n", path, strerror(errno));
        return 1;
    }

    struct stat st;
    int error = lstat(path, &st) ? errno : 0;
    bool link = !error && S_ISLNK(st.st_mode);
    if (link && resolve_path(path, EXISTING, result)) error = errno;
    bool broken = link && (error == ENOENT || error == ENOTDIR || error == ELOOP);
    if (opt->broken) {
        if (!error) return 0;
        if (broken) return emit(NULL, path, true);
    }
    bool valid = link && !error;
    const char *status = error ? failure_status(error) : link ? "ok" : "not-link";
    if (opt->mode == RAW && !opt->zero) {
        if (emit(status, path, false)) return -1;
        return !valid;
    }
    if (valid) return opt->mode == EXISTING ? emit(NULL, result, opt->zero) : 0;

    if (error) fprintf(stderr, "readlink: %s: %s: %s\n", path, status, strerror(error));
    else fprintf(stderr, "readlink: %s: %s\n", path, status);
    /* Only a confirmed symlink with a broken target belongs in the NUL list. */
    if (opt->mode == RAW && broken) {
        if (emit(NULL, path, true)) return -1;
    }
    return 1;
}

static int process_list(const char *name, const struct options *opt) {
    bool use_stdin = !strcmp(name, "-");
    int fd = use_stdin ? STDIN_FILENO : open(name, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "readlink: %s: %s\n", name, strerror(errno));
        return 1;
    }
    char buf[4096], path[PATH_MAX];
    size_t len = 0;
    int failed = 0;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || (!n && len)) {
            fprintf(stderr, "readlink: %s: %s\n", name,
                    n < 0 ? strerror(errno) : "unterminated path");
            failed = 1;
            break;
        }
        if (!n) break;
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i]) {
                /* Saturate until the delimiter; never resolve a truncated name. */
                if (len < sizeof(path)) path[len++] = buf[i];
                continue;
            }
            if (!len || len == sizeof(path)) {
                fprintf(stderr, "readlink: %s: %s\n", name,
                        len ? "path too long" : "empty path");
                failed = 1;
            } else {
                path[len] = 0;
                int rc = process_path(path, opt);
                if (rc < 0) { failed = 1; goto done; }
                failed |= rc;
            }
            len = 0;
        }
    }
done:
    if (!use_stdin && close(fd)) {
        fprintf(stderr, "readlink: %s: %s\n", name, strerror(errno));
        return 1;
    }
    return failed;
}

int main(int argc, char **argv) {
    struct options opt = { .mode = RAW };
    const char *list = NULL;
    int i = 1, failed = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; ++i) {
        if (!strcmp(argv[i], "--")) { ++i; break; }
        if (!strcmp(argv[i], "--check")) { opt.check = true; continue; }
        if (!strcmp(argv[i], "--broken0")) { opt.check = opt.zero = opt.broken = true; continue; }
        if (!strcmp(argv[i], "--zero")) { opt.zero = true; continue; }
        if (!strncmp(argv[i], "--files0-from=", 14)) {
            if (list || !argv[i][14]) goto usage;
            list = argv[i] + 14;
            continue;
        }
        for (const char *p = argv[i] + 1; *p; ++p) {
            if (*p == 'f') opt.mode = LAST_MISSING;
            else if (*p == 'e') opt.mode = EXISTING;
            else if (*p == 'm') opt.mode = MISSING;
            else if (*p == 'z') opt.zero = true;
            else goto usage;
        }
    }
    if (opt.broken && opt.mode != RAW) goto usage;
    if (opt.check && opt.mode != RAW && opt.mode != EXISTING) goto usage;
    if (list) {
        if (i != argc) goto usage;
        return process_list(list, &opt);
    }
    if (i == argc) goto usage;
    for (; i < argc; ++i) {
        int rc = process_path(argv[i], &opt);
        if (rc < 0) return 1;
        failed |= rc;
    }
    return failed;
usage:
    fprintf(stderr, "usage: readlink [-f|-e|-m] [-z|--zero] [--check] "
                    "(--files0-from=FILE | [--] PATH...)\n"
                    "  --files0-from=-  read NUL-separated paths from stdin\n"
                    "  --broken0        export broken link names for ln --repair (NUL-separated)\n"
                    "  --check          report status and original path\n"
                    "  --check -z       list missing or looping links, NUL-terminated\n"
                    "  --check -e       output only resolved targets of valid links\n");
    return 2;
}
