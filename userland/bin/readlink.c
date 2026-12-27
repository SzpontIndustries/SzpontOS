/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include "link_paths.h"

struct options {
    enum path_mode mode;
    bool check, zero;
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
    if (opt->mode == RAW && link && (error == ENOENT || error == ENOTDIR || error == ELOOP)) {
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
                    "  --check          report status and original path\n"
                    "  --check -z       list missing or looping links, NUL-terminated\n"
                    "  --check -e       output only resolved targets of valid links\n");
    return 2;
}
