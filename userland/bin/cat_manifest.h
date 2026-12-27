#ifndef CAT_MANIFEST_H
#define CAT_MANIFEST_H

enum { MANIFEST_BYTES = 1024 * 1024, MANIFEST_FILES = 4096 };

/* Keep the original NUL-separated records packed, including duplicates.
 * The extra byte distinguishes an exact-limit list from an oversized one. */
static int read_manifest(int fd, const char *source, char *paths, size_t *length) {
    size_t used = 0, start = 0, count = 0;
    const char *error = NULL;
    for (;;) {
        size_t room = MANIFEST_BYTES + 1 - used;
        ssize_t n = read(fd, paths + used, room < 8192 ? room : 8192);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            error = strerror(errno);
            break;
        }
        if (!n) {
            if (start != used) error = "missing terminating NUL";
            break;
        }
        if (used + n > MANIFEST_BYTES) {
            error = "manifest exceeds 1 MiB";
            break;
        }
        size_t end = used + n;
        for (; used < end; ++used) {
            if (count == MANIFEST_FILES) {
                error = "too many files";
                break;
            }
            if (!paths[used]) {
                if (used == start) {
                    error = "empty file name";
                    break;
                }
                start = used + 1;
                ++count;
            } else if (used - start >= PATH_MAX - 1) {
                error = "path too long";
                break;
            }
        }
        if (error) break;
    }
    if (error) {
        fprintf(stderr, "cat: %s: record %zu: %s\n", source, count + 1, error);
        return 1;
    }
    *length = used;
    return 0;
}

static int copy_manifest(const char *source) {
    bool from_stdin = !strcmp(source, "-");
    int fd = STDIN_FILENO;
    if (from_stdin) source = "standard input";
    else {
        do fd = open(source, O_RDONLY); while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            fprintf(stderr, "cat: %s: %s\n", source, strerror(errno));
            return 1;
        }
    }
    size_t length = 0;
    char *paths = malloc(MANIFEST_BYTES + 1);
    int status = check_input(fd, source, false);
    if (!paths) {
        fprintf(stderr, "cat: %s: out of memory\n", source);
        status = 1;
    }
    if (!status) status = read_manifest(fd, source, paths, &length);
    if (!from_stdin && close(fd)) {
        fprintf(stderr, "cat: %s: %s\n", source, strerror(errno));
        status = 1;
    }

    /* Bound descriptor usage. Check every path before emitting anything,
     * then check the actual reopened descriptor again in case it changed. */
    for (size_t i = 0; !status && i < length; i += strlen(paths + i) + 1)
        status = process_file(paths + i, true, true);
    if (!status) {
        for (size_t i = 0; i < length; i += strlen(paths + i) + 1)
            status |= process_file(paths + i, true, false);
    }
    free(paths);
    return status;
}

#endif
