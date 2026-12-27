#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct input {
    const char *name;
    int fd;
    uint64_t skip;
    size_t pos, end;
    int read_error;
    unsigned char data[16384];
};

static bool silent, list;

static int usage(void) {
    fprintf(stderr, "Usage: cmp [-s | -l] [-n COUNT] [-i SKIP1[:SKIP2]] [--] FILE1 [FILE2 [SKIP1 [SKIP2]]]\n"
                    "       cmp --files0-from=FILE [--retry0] [--] SOURCE_DIR DEST_DIR\n"
                    "  FILE contains NUL-terminated relative document paths (- reads stdin).\n"
                    "  --retry0  write only different or missing copies as NUL paths to stdout\n"
                    "            for cp --parents --files0-from=- from SOURCE_DIR; report on stderr.\n"
                    "  Exit: 0 identical, 1 copies need transfer, 2 verification incomplete.\n");
    return 2;
}

static bool number(const char *s, uint64_t *out, const char **rest) {
    uint64_t value = 0;
    if (*s < '0' || *s > '9') return false;
    while (*s >= '0' && *s <= '9') {
        unsigned digit = *s++ - '0';
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *out = value;
    if (rest) *rest = s;
    return rest || !*s;
}

static int failure(const char *name) {
    if (!silent) fprintf(stderr, "cmp: %s: %s\n", name, strerror(errno));
    return 2;
}

static bool write_all(int fd, const char *s, size_t size) {
    while (size) {
        ssize_t n = write(fd, s, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (!n) errno = EIO;
            return false;
        }
        size -= n;
        s += n;
    }
    return true;
}

static bool text(int fd, const char *s) {
    return write_all(fd, s, strlen(s));
}

static int difference(struct input *a, struct input *b, uint64_t byte, uint64_t line) {
    char msg[96];
    snprintf(msg, sizeof(msg), " differ: byte %lu, line %lu\n", (unsigned long)byte, (unsigned long)line);
    if (!text(STDOUT_FILENO, a->name) || !text(STDOUT_FILENO, " ") ||
        !text(STDOUT_FILENO, b->name) || !text(STDOUT_FILENO, msg))
        return failure("standard output");
    return 1;
}

static int shorter(struct input *in, uint64_t count) {
    if (silent) return 1;
    char msg[64];
    snprintf(msg, sizeof(msg), " after byte %lu\n", (unsigned long)count);
    if (!text(STDERR_FILENO, "cmp: EOF on ") || !text(STDERR_FILENO, in->name) ||
        !text(STDERR_FILENO, msg)) return 2;
    return 1;
}

/* Keep the unconsumed tail when the other input returns a shorter block. */
static bool refill(struct input *in, uint64_t limit) {
    if (in->pos < in->end) return true;
    size_t want = limit < sizeof(in->data) ? limit : sizeof(in->data);
    ssize_t n;
    do {
        n = read(in->fd, in->data, want);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        in->read_error = errno;
        return false;
    }
    in->pos = 0;
    in->end = n;
    return true;
}

static bool skip_prefix(struct input *in) {
    uint64_t left = in->skip;
    if (!left) return true;

    /* SzpontOS can accept SEEK_CUR even on a pipe without consuming data. */
    struct stat st;
    if (fstat(in->fd, &st) == 0 && S_ISREG(st.st_mode)) {
        off_t pos;
        do {
            pos = lseek(in->fd, 0, SEEK_CUR);
        } while (pos < 0 && errno == EINTR);
        if (pos >= 0) {
            if (left > (uint64_t)(INT64_MAX - pos)) left = INT64_MAX - pos;
            do {
                pos = lseek(in->fd, (off_t)left, SEEK_CUR);
            } while (pos < 0 && errno == EINTR);
            if (pos >= 0) return true;
            left = in->skip;
        }
    }
    while (left) {
        if (!refill(in, left)) return false;
        if (!in->end) break;
        left -= in->end;
        in->pos = in->end;
    }
    return true;
}

static int compare(struct input *a, struct input *b, uint64_t limit) {
    if (!limit) return 0;
    if (!skip_prefix(a)) return failure(a->name);
    if (!skip_prefix(b)) return failure(b->name);

    uint64_t done = 0, line = 1;
    int status = 0;
    while (done < limit) {
        if (!refill(a, limit - done)) return failure(a->name);
        if (!refill(b, limit - done)) return failure(b->name);
        size_t na = a->end - a->pos, nb = b->end - b->pos;
        if (!na || !nb) return na == nb ? status : shorter(na ? b : a, done);

        size_t n = na < nb ? na : nb;
        const unsigned char *x = a->data + a->pos, *y = b->data + b->pos;
        if (silent) {
            if (memcmp(x, y, n)) return 1;
        } else if (list) {
            char out[8192];
            size_t used = 0;
            for (size_t i = 0; i < n; i++) {
                if (x[i] == y[i]) continue;
                status = 1;
                /* 20 decimal digits, two octal bytes, separators and NUL. */
                if (sizeof(out) - used < 32) {
                    if (!write_all(STDOUT_FILENO, out, used)) return failure("standard output");
                    used = 0;
                }
                used += snprintf(out + used, sizeof(out) - used, "%lu %3o %3o\n",
                                 (unsigned long)(done + i + 1), (unsigned)x[i], (unsigned)y[i]);
            }
            if (!write_all(STDOUT_FILENO, out, used)) return failure("standard output");
        } else {
            for (size_t i = 0; i < n; i++) {
                if (x[i] != y[i]) return difference(a, b, done + i + 1, line);
                if (x[i] == '\n') line++;
            }
        }
        a->pos += n;
        b->pos += n;
        done += n;
    }
    return status;
}

#include "cmp_collection.h"

int main(int argc, char **argv) {
    static struct input inputs[2] = {{.fd = -1}, {.fd = -1}};
    uint64_t limit = UINT64_MAX;
    bool have_skip = false, have_limit = false, retry0 = false;
    const char *manifest = NULL;
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        const char *p = argv[i++] + 1;
        if (!strcmp(p, "-")) break;
        if (!strcmp(p, "-retry0")) {
            retry0 = true;
            continue;
        }
        if (!strncmp(p, "-files0-from=", 13) || !strcmp(p, "-files0-from")) {
            if (manifest || (!p[12] && i == argc)) return usage();
            manifest = p[12] ? p + 13 : argv[i++];
            if (!*manifest) return usage();
            continue;
        }
        while (*p) {
            char opt = *p++;
            if (opt == 's') silent = true;
            else if (opt == 'l') list = true;
            else if (opt == 'n' || opt == 'i') {
                if (!*p && i == argc) return usage();
                const char *arg = *p ? p : argv[i++];
                if (opt == 'n') {
                    have_limit = true;
                    if (!number(arg, &limit, NULL)) return usage();
                } else {
                    const char *rest;
                    if (!number(arg, &inputs[0].skip, &rest)) return usage();
                    inputs[1].skip = inputs[0].skip;
                    if (*rest && (*rest != ':' || !number(rest + 1, &inputs[1].skip, NULL)))
                        return usage();
                    have_skip = true;
                }
                break;
            } else return usage();
        }
    }
    int count = argc - i;
    if (manifest || retry0) {
        if (!manifest || count != 2 || silent || list || have_skip || have_limit) return usage();
        signal(SIGPIPE, SIG_IGN);
        return compare_collection(manifest, argv + i, retry0, inputs);
    }
    if ((silent && list) || count < 1 || count > (have_skip ? 2 : 4)) return usage();
    inputs[0].name = argv[i];
    inputs[1].name = count > 1 ? argv[i + 1] : "-";
    for (int j = 2; j < count; j++)
        if (!number(argv[i + j], &inputs[j - 2].skip, NULL)) return usage();

    signal(SIGPIPE, SIG_IGN);
    /* Validate stdin before open() can reuse a closed descriptor zero. */
    bool stdin_a = !strcmp(inputs[0].name, "-"), stdin_b = !strcmp(inputs[1].name, "-");
    if (stdin_a || stdin_b) {
        while (fcntl(STDIN_FILENO, F_GETFD, 0UL) < 0)
            if (errno != EINTR) return failure("-");
        if (stdin_a && stdin_b) return inputs[0].skip == inputs[1].skip ? 0 : usage();
    }
    int status = 0;
    for (int j = 0; j < 2; j++) {
        struct input *in = &inputs[j];
        if (!strcmp(in->name, "-")) {
            in->fd = STDIN_FILENO;
            continue;
        }
        do {
            in->fd = open(in->name, O_RDONLY);
        } while (in->fd < 0 && errno == EINTR);
        if (in->fd < 0) {
            status = failure(in->name);
            break;
        }
    }
    if (!status) status = compare(&inputs[0], &inputs[1], limit);
    for (int j = 0; j < 2; j++) {
        struct input *in = &inputs[j];
        if (in->fd >= 0 && strcmp(in->name, "-") && close(in->fd) < 0)
            status = failure(in->name);
    }
    return status;
}
