#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool number, nonblank, squeeze, ends, tabs, visible;
static struct stat output;

static void write_all(const unsigned char *data, size_t len) {
    while (len) {
        ssize_t n = write(STDOUT_FILENO, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            fprintf(stderr, "cat: standard output: %s\n", strerror(n < 0 ? errno : EIO));
            exit(1);
        }
        data += n;
        len -= n;
    }
}

/* All operands form one logical stream, including CRLF split across files. */
static bool pending_cr;

static void transform(const unsigned char *data, size_t len) {
    static bool line_start = true, previous_blank;
    static unsigned long line;
    unsigned char buf[8192];
    size_t used = 0;

    for (size_t i = 0; i < len; i++) {
        unsigned char c = data[i];
        /* Reserve space for a 20-digit number, tab and escaped byte. */
        if (sizeof(buf) - used < 32) {
            write_all(buf, used);
            used = 0;
        }
        if (pending_cr) {
            if (c == '\n') {
                buf[used++] = '^';
                buf[used++] = 'M';
            } else {
                buf[used++] = '\r';
            }
            pending_cr = false;
        }
        if (line_start) {
            bool blank = c == '\n';
            if (squeeze && blank && previous_blank) continue;
            previous_blank = blank;
            if (number && !(nonblank && blank))
                used += snprintf((char *)buf + used, sizeof(buf) - used, "%6lu\t", ++line);
        }
        line_start = c == '\n';
        if (line_start) {
            if (ends) buf[used++] = '$';
        } else if (c == '\t') {
            if (tabs) {
                buf[used++] = '^';
                c = 'I';
            }
        } else if (visible) {
            if (c >= 128) {
                buf[used++] = 'M';
                buf[used++] = '-';
                c -= 128;
            }
            if (c < 32 || c == 127) {
                buf[used++] = '^';
                c ^= 64;
            }
        } else if (ends && c == '\r') {
            pending_cr = true;
            continue;
        }
        buf[used++] = c;
    }
    write_all(buf, used);
}

static int copy_stream(int fd, const char *name) {
    if (S_ISREG(output.st_mode)) {
        struct stat input;
        if (fstat(fd, &input) < 0) {
            fprintf(stderr, "cat: %s: %s\n", name, strerror(errno));
            return 1;
        }
        if (S_ISREG(input.st_mode) && input.st_dev == output.st_dev && input.st_ino == output.st_ino) {
            fprintf(stderr, "cat: %s: input file is output file\n", name);
            return 1;
        }
    }

    unsigned char buffer[4096];
    for (;;) {
        ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "cat: %s: %s\n", name, strerror(errno));
            return 1;
        }
        if (!count) return 0;
        if (number || squeeze || ends || tabs || visible)
            transform(buffer, (size_t)count);
        else
            write_all(buffer, (size_t)count);
    }
}

int main(int argc, char *argv[]) {
    int files = 0;
    bool options = true;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) {
            argv[++files] = argv[i];
        } else if (!strcmp(arg, "--")) {
            options = false;
        } else {
            for (const char *p = arg + 1; *p; p++) {
                switch (*p) {
                case 'n': number = true; break;
                case 'b': number = nonblank = true; break;
                case 's': squeeze = true; break;
                case 'E': ends = true; break;
                case 'T': tabs = true; break;
                case 'v': visible = true; break;
                case 'e': visible = ends = true; break;
                case 't': visible = tabs = true; break;
                case 'A': visible = ends = tabs = true; break;
                case 'u': break; /* Each read is already written immediately. */
                default:
                    fprintf(stderr, "cat: invalid option -- '%c'\n", *p);
                    return 1;
                }
            }
        }
    }

    signal(SIGPIPE, SIG_IGN);
    if (fstat(STDOUT_FILENO, &output) < 0) {
        fprintf(stderr, "cat: standard output: %s\n", strerror(errno));
        return 1;
    }
    int status = 0;
    if (!files) status = copy_stream(STDIN_FILENO, "standard input");
    for (int i = 1; i <= files; i++) {
        int from_stdin = !strcmp(argv[i], "-");
        int fd = from_stdin ? STDIN_FILENO : open(argv[i], O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "cat: %s: %s\n", argv[i], strerror(errno));
            status = 1;
            continue;
        }
        if (copy_stream(fd, from_stdin ? "standard input" : argv[i])) status = 1;
        if (!from_stdin && close(fd)) {
            fprintf(stderr, "cat: %s: %s\n", argv[i], strerror(errno));
            status = 1;
        }
    }
    if (pending_cr) write_all((const unsigned char *)"\r", 1);
    return status;
}
