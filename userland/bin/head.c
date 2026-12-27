#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BLOCK_SIZE 16384

struct limit {
    uint64_t count;
    bool bytes;
    bool omit;
};

static bool parse_count(const char *s, struct limit *limit) {
    limit->omit = *s == '-';
    if (*s == '-' || *s == '+') s++;
    if (!*s) return false;
    uint64_t value = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        unsigned digit = *s - '0';
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    limit->count = value;
    return true;
}

static bool write_all(const char *data, size_t len) {
    while (len) {
        ssize_t n = write(STDOUT_FILENO, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (!n) errno = EIO;
            return false;
        }
        data += n;
        len -= n;
    }
    return true;
}

static ssize_t read_block(int fd, char *data, size_t len) {
    ssize_t n;
    do {
        n = read(fd, data, len);
    } while (n < 0 && errno == EINTR);
    return n;
}

static off_t seek_relative(int fd, off_t offset) {
    off_t pos;
    do {
        pos = lseek(fd, offset, SEEK_CUR);
    } while (pos < 0 && errno == EINTR);
    return pos;
}

static bool can_rewind(int fd) {
    /* A successful SEEK_CUR alone doesn't distinguish pipes on SzpontOS. */
    struct stat st;
    while (fstat(fd, &st) < 0) {
        if (errno != EINTR) return false;
    }
    return (S_ISREG(st.st_mode) || S_ISBLK(st.st_mode)) && seek_relative(fd, 0) >= 0;
}

enum result { OK, INPUT_ERROR, OUTPUT_ERROR };

static enum result prefix(int fd, struct limit limit) {
    if (!limit.count) return OK;
    bool rewindable = !limit.bytes && can_rewind(fd);
    char buf[BLOCK_SIZE];
    size_t used = 0;
    while (limit.count) {
        size_t want = sizeof(buf) - used;
        /* On streams each byte could be a newline. Never take the next record. */
        if (!rewindable && limit.count < want) want = limit.count;
        ssize_t n = read_block(fd, buf + used, want);
        if (n <= 0) {
            int saved = errno;
            if (!write_all(buf, used)) return OUTPUT_ERROR;
            errno = saved;
            return n < 0 ? INPUT_ERROR : OK;
        }
        size_t end = used + n;
        bool flush = limit.bytes;
        if (limit.bytes) {
            limit.count -= n;
            used = end;
        } else {
            while (used < end) {
                if (buf[used++] != '\n') continue;
                flush = true;
                if (--limit.count == 0) break;
            }
            if (used < end && seek_relative(fd, -(off_t)(end - used)) < 0)
                return INPUT_ERROR;
        }
        if (flush || used == sizeof(buf)) {
            if (!write_all(buf, used)) return OUTPUT_ERROR;
            used = 0;
        }
    }
    return OK;
}

struct block {
    struct block *next;
    size_t start, end;
    char data[BLOCK_SIZE];
};

/* Grow only with the actual suffix, even for counts close to UINT64_MAX.
 * Count line starts so an unterminated final record needs no EOF correction. */
static enum result omit_suffix(int fd, struct limit limit) {
    /* Negative zero omits nothing, including a partial final line. */
    if (!limit.count) limit.bytes = true;
    struct block *first = NULL, *last = NULL;
    int saved;
    bool line_start = true;
    enum result result = OK;
    for (;;) {
        if (!last || last->end == BLOCK_SIZE) {
            struct block *b = malloc(sizeof(*b));
            if (!b) {
                errno = ENOMEM;
                result = INPUT_ERROR;
                break;
            }
            b->next = NULL;
            b->start = b->end = 0;
            if (last) last->next = b;
            else first = b;
            last = b;
        }
        char *data = last->data + last->end;
        ssize_t n = read_block(fd, data, BLOCK_SIZE - last->end);
        if (n <= 0) {
            if (n < 0) result = INPUT_ERROR;
            break;
        }
        last->end += n;
        size_t records = n;
        if (!limit.bytes) {
            records = 0;
            for (ssize_t i = 0; i < n; i++) {
                if (line_start) records++;
                line_start = data[i] == '\n';
            }
        }
        size_t keep = records < limit.count ? records : limit.count;
        limit.count -= keep;
        size_t emit = records - keep;
        while (emit) {
            size_t start = first->start;
            if (limit.bytes) {
                size_t available = first->end - start;
                size_t take = emit < available ? emit : available;
                first->start += take;
                emit -= take;
            } else {
                while (emit && first->start < first->end) {
                    if (first->data[first->start++] == '\n') emit--;
                }
            }
            if (!write_all(first->data + start, first->start - start)) {
                result = OUTPUT_ERROR;
                goto done;
            }
            if (first->start == first->end && first != last) {
                struct block *old = first;
                first = first->next;
                free(old);
            }
        }
    }
done:
    saved = errno;
    while (first) {
        struct block *next = first->next;
        free(first);
        first = next;
    }
    errno = saved;
    return result;
}

int main(int argc, char **argv) {
    struct limit limit = {.count = 10};
    int headers = 0;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        for (const char *p = argv[i] + 1; *p; p++) {
            if (*p == 'q' || *p == 'v') {
                headers = *p == 'v' ? 1 : -1;
                continue;
            }
            if (*p != 'n' && *p != 'c') {
                fprintf(stderr, "Usage: head [-qv] [-n COUNT | -c COUNT] [--] [FILE ...]\n");
                return 1;
            }
            limit.bytes = *p == 'c';
            const char *arg = p[1] ? p + 1 : argv[++i];
            if (!arg || !parse_count(arg, &limit)) {
                fprintf(stderr, "head: invalid count for -%c: '%s'\n", *p, arg ? arg : "");
                return 1;
            }
            break;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    bool show = headers > 0 || (!headers && argc - i > 1);
    bool printed = false;
    int status = 0;
    do {
        const char *path = i < argc ? argv[i] : "-";
        bool from_stdin = !strcmp(path, "-");
        const char *name = from_stdin ? "standard input" : path;
        int fd = STDIN_FILENO;
        if (!from_stdin) {
            do {
                fd = open(path, O_RDONLY, 0);
            } while (fd < 0 && errno == EINTR);
            if (fd < 0) {
                fprintf(stderr, "head: cannot open '%s': %s\n", name, strerror(errno));
                status = 1;
                continue;
            }
        }
        enum result result = OK;
        if (show) {
            if ((printed && !write_all("\n", 1)) || !write_all("==> ", 4) ||
                !write_all(name, strlen(name)) || !write_all(" <==\n", 5))
                result = OUTPUT_ERROR;
            printed = true;
        }
        if (result == OK)
            result = limit.omit ? omit_suffix(fd, limit) : prefix(fd, limit);
        if (result != OK) {
            fprintf(stderr, "head: %s: %s\n", result == OUTPUT_ERROR ? "standard output" : name,
                    strerror(errno));
            status = 1;
        }
        if (!from_stdin && close(fd) < 0) {
            fprintf(stderr, "head: %s: %s\n", name, strerror(errno));
            status = 1;
        }
        if (result == OUTPUT_ERROR) break;
    } while (++i < argc);
    return status;
}
