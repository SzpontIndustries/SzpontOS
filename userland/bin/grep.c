/*
 * SzpontOS - POSIX grep (Pattern matching utility)
 * Inspired by FreeBSD usr.bin/grep/
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <regex.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static struct {
    bool ignore_case, invert, number, count, list, quiet, whole;
    bool recursive, follow, color, multiple;
    char syntax, prefix;
} opt;
static bool found, failed, output_failed;

typedef struct {
    char *text;
    size_t len;
    regex_t regex;
} Pattern;

static Pattern *patterns;
static size_t npatterns, capacity;

static void usage(void) {
    fprintf(stderr, "Usage: grep [-ivnclqxHh] [-rR] [-EF] [-e pattern] [-f file] [pattern] [file ...]\n"
                    "  -r  Search recursively (default: .); follow only command-line links\n"
                    "  -R  Also follow symbolic links inside directories\n"
                    "  -E  Use extended regular expressions\n"
                    "  -F  Match fixed strings\n"
                    "  -e  Add a pattern (repeatable)\n"
                    "  -f  Add patterns from a file, one per line (- for stdin; repeatable)\n"
                    "  -x  Match the entire line\n"
                    "  -i  Ignore case distinctions\n"
                    "  -v  Select non-matching lines\n"
                    "  -n  Print line numbers\n"
                    "  -H  Always print filename prefixes\n"
                    "  -h  Suppress filename prefixes\n"
                    "  -c  Count selected lines per file\n"
                    "  -l  List files with selected lines\n"
                    "  -q  Stop silently at the first selected line\n");
}

static void report(const char *name) {
    int error = errno;
    fprintf(stderr, "grep: %s: %s\n", name, strerror(error ? error : EIO));
    failed = true;
}

static bool stopped(void) {
    return output_failed || (opt.quiet && found);
}

/* A signal can interrupt a refill halfway through a line. Keep the prefix
 * across retries, and reserve a byte for the output newline or pattern NUL. */
static int read_line(FILE *file, char **line, size_t *size, size_t *len) {
    *len = 0;
    for (;;) {
        int c = fgetc(file);
        if (c == EOF) {
            if (ferror(file)) {
                if (errno != EINTR) return -1;
                clearerr(file);
                continue;
            }
            if (!*len) return 0;
        }
        if (*len == *size) {
            if (*size > SSIZE_MAX / 2) {
                errno = EOVERFLOW;
                return -1;
            }
            size_t next = *size ? *size * 2 : 256;
            char *buf = realloc(*line, next);
            if (!buf) return -1;
            *line = buf;
            *size = next;
        }
        if (c == EOF || c == '\n') return 1;
        (*line)[(*len)++] = (char)c;
    }
}

static void add_pattern(const char *text, size_t len) {
    if (npatterns == capacity) {
        if (capacity > SSIZE_MAX / sizeof(Pattern) / 2) {
            errno = EOVERFLOW;
            goto error;
        }
        capacity = capacity ? capacity * 2 : 8;
        Pattern *p = realloc(patterns, capacity * sizeof(*p));
        if (!p) goto error;
        patterns = p;
    }
    char *copy = malloc(len + 1);
    if (!copy) goto error;
    memcpy(copy, text, len);
    copy[len] = '\0';
    patterns[npatterns++] = (Pattern){.text = copy, .len = len};
    return;
error:
    report("patterns");
    exit(2);
}

static void add_patterns(const char *text) {
    for (;;) {
        const char *end = strchr(text, '\n');
        add_pattern(text, end ? (size_t)(end - text) : strlen(text));
        if (!end) break;
        text = end + 1;
    }
}

static bool load_patterns(const char *name) {
    FILE *file = stdin;
    if (strcmp(name, "-")) {
        do file = fopen(name, "r"); while (!file && errno == EINTR);
        if (!file) {
            report(name);
            return false;
        }
    }
    char *line = NULL;
    size_t size = 0, len;
    int status;
    while ((status = read_line(file, &line, &size, &len)) > 0)
        add_pattern(line, len);
    if (status < 0) report(name);
    free(line);
    if (file != stdin && fclose(file) == EOF) report(name);
    return !failed;
}

static bool literal_search(void) {
    return opt.syntax == 'F' && !opt.ignore_case;
}

static bool compile_patterns(void) {
    if (literal_search()) return true;
    int flags = opt.whole ? 0 : REG_NOSUB;
    if (opt.ignore_case) flags |= REG_ICASE;
    if (opt.syntax) flags |= REG_EXTENDED;
    for (size_t i = 0; i < npatterns; ++i) {
        Pattern *p = &patterns[i];
        if (memchr(p->text, '\0', p->len)) {
            fprintf(stderr, "grep: NUL in pattern unsupported by regex engine\n");
            return false;
        }
        char *quoted = NULL;
        /* Reuse the engine's Unicode case folding for -Fi. */
        if (opt.syntax == 'F') {
            quoted = malloc(2 * p->len + 1);
            if (!quoted) {
                report("pattern");
                return false;
            }
            char *out = quoted;
            for (const char *s = p->text; *s; ++s) {
                if (strchr("\\.^$[()|*+?{", *s)) *out++ = '\\';
                *out++ = *s;
            }
            *out = '\0';
        }
        int err = regcomp(&p->regex, quoted ? quoted : p->text, flags);
        free(quoted);
        if (err) {
            char msg[128];
            regerror(err, &p->regex, msg, sizeof(msg));
            fprintf(stderr, "grep: invalid regex '%s': %s\n", p->text, msg);
            return false;
        }
    }
    return true;
}

static int matches(const char *line, size_t len, const char *name, size_t number) {
    for (size_t i = 0; i < npatterns; ++i) {
        Pattern *p = &patterns[i];
        if (literal_search()) {
            if (opt.whole) {
                if (len == p->len && !memcmp(line, p->text, len)) return 1;
            } else if (memmem(line, len, p->text, p->len)) return 1;
            continue;
        }
        regmatch_t bounds = {0, len};
        int err = regexec(&p->regex, line, 1, &bounds, REG_STARTEND);
        if (!err) {
            if (!opt.whole || (bounds.rm_so == 0 && bounds.rm_eo == (regoff_t)len)) return 1;
            continue;
        }
        if (err != REG_NOMATCH) {
            char msg[128];
            regerror(err, &p->regex, msg, sizeof(msg));
            fprintf(stderr, "grep: %s:%zu: %s\n", name, number, msg);
            failed = true;
            return -1;
        }
    }
    return 0;
}

static void grep_file(FILE *file, const char *name, bool nested) {
    bool prefix = opt.prefix ? opt.prefix == 'H' : nested || opt.multiple;
    char *line = NULL;
    size_t size = 0, number = 0, count = 0, len;
    for (;;) {
        int status = read_line(file, &line, &size, &len);
        if (status <= 0) {
            if (status < 0) report(name);
            else if (opt.count && !opt.list && !opt.quiet) {
                if (prefix && printf("%s:", name) < 0) goto write_error;
                if (printf("%zu\n", count) < 0) goto write_error;
            }
            break;
        }
        ++number;
        line[len] = '\0';
        int match = matches(line, len, name, number);
        if (match < 0) break;
        if (match == opt.invert) continue;
        found = true;
        if (opt.quiet) break;
        if (opt.list) {
            if (printf("%s\n", name) < 0) goto write_error;
            break;
        }
        ++count;
        if (opt.count) continue;
        if (prefix && printf(opt.color ? "\033[35m%s\033[0m:" : "%s:", name) < 0) goto write_error;
        if (opt.number && printf(opt.color ? "\033[32m%zu\033[0m:" : "%zu:", number) < 0) goto write_error;
        line[len++] = '\n';
        if (fwrite(line, 1, len, stdout) != (size_t)len || ferror(stdout)) goto write_error;
    }
    free(line);
    return;

write_error:
    report("stdout");
    output_failed = true;
    free(line);
}

/* One descriptor per active directory, independent of directory width. */
enum { MAX_DEPTH = 64 };
static struct { dev_t dev; ino_t ino; } ancestors[MAX_DEPTH];
static char path[PATH_MAX];

static void search(int parent, const char *name, size_t depth) {
    bool follow = !depth || opt.follow;
    struct stat st;
    int rc;
    do {
        rc = fstatat(parent, name, &st, follow ? 0 : AT_SYMLINK_NOFOLLOW);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        report(path);
        return;
    }
    bool directory = S_ISDIR(st.st_mode);
    if (directory && (!opt.recursive || depth == MAX_DEPTH)) {
        fprintf(stderr, "grep: %s: %s\n", path, opt.recursive ? "directory depth limit exceeded" : "is a directory");
        failed = true;
        return;
    }
    /* Skip physical links, devices and FIFOs discovered during traversal. */
    if (depth && !directory && !S_ISREG(st.st_mode)) return;
    int flags = O_RDONLY | (follow ? 0 : O_NOFOLLOW);
    if (directory) flags |= O_DIRECTORY;
    else if (depth) flags |= O_NONBLOCK;
    int fd;
    do fd = openat(parent, name, flags); while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        report(path);
        return;
    }
    struct stat actual;
    do rc = fstat(fd, &actual); while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        report(path);
        close(fd);
        return;
    }
    if (actual.st_dev != st.st_dev || actual.st_ino != st.st_ino) {
        fprintf(stderr, "grep: %s: file changed during traversal\n", path);
        failed = true;
        close(fd);
        return;
    }
    if (!directory) {
        FILE *file = fdopen(fd, "r");
        if (!file) {
            report(path);
            close(fd);
            return;
        }
        grep_file(file, path, depth != 0);
        if (fclose(file) == EOF) report(path);
        return;
    }

    for (size_t i = 0; i < depth; ++i) {
        if (ancestors[i].dev == st.st_dev && ancestors[i].ino == st.st_ino) {
            fprintf(stderr, "grep: %s: warning: recursive directory loop\n", path);
            close(fd);
            return;
        }
    }
    ancestors[depth].dev = st.st_dev;
    ancestors[depth].ino = st.st_ino;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        report(path);
        close(fd);
        return;
    }
    size_t len = strlen(path);
    size_t start = len + (len && path[len - 1] != '/');
    while (!stopped()) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno == EINTR) continue;
            if (errno) report(path);
            break;
        }
        const char *child = entry->d_name;
        if (!strcmp(child, ".") || !strcmp(child, "..")) continue;
        size_t n = strlen(child);
        if (n >= sizeof(path) - start) {
            fprintf(stderr, "grep: %s/%s: path too long\n", path, child);
            failed = true;
            continue;
        }
        if (start != len) path[len] = '/';
        memcpy(path + start, child, n + 1);
        search(fd, child, depth + 1);
        path[len] = '\0';
    }
    if (closedir(dir) < 0) report(path);
}

int main(int argc, char **argv) {
    setlocale(LC_CTYPE, "");
    bool explicit_patterns = false; /* An empty -f file supplies zero patterns. */
    int i = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        char *arg = argv[i++];
        if (!strcmp(arg, "--")) break;
        if (!strcmp(arg, "--help")) {
            usage();
            return 0;
        }
        while (*++arg) {
            switch (*arg) {
            case 'i': opt.ignore_case = true; break;
            case 'v': opt.invert = true; break;
            case 'n': opt.number = true; break;
            case 'c': opt.count = true; break;
            case 'l': opt.list = true; break;
            case 'q': opt.quiet = true; break;
            case 'x': opt.whole = true; break;
            case 'H': case 'h': opt.prefix = *arg; break;
            case 'r': case 'R':
                opt.recursive = true;
                opt.follow = *arg == 'R';
                break;
            case 'E': case 'F':
                if (opt.syntax && opt.syntax != *arg) {
                    fprintf(stderr, "grep: -E and -F are mutually exclusive\n");
                    return 2;
                }
                opt.syntax = *arg;
                break;
            case 'e': case 'f': {
                char option = *arg;
                if (!arg[1] && i == argc) {
                    usage();
                    return 2;
                }
                const char *value = arg[1] ? arg + 1 : argv[i++];
                arg += strlen(arg) - 1;
                explicit_patterns = true;
                if (option == 'e') add_patterns(value);
                else if (!load_patterns(value)) return 2;
                break;
            }
            default:
                fprintf(stderr, "grep: invalid option -- '%c'\n", *arg);
                usage();
                return 2;
            }
        }
    }
    if (!explicit_patterns) {
        if (i == argc) {
            usage();
            return 2;
        }
        add_patterns(argv[i++]);
    }
    if (!compile_patterns()) return 2;
    signal(SIGPIPE, SIG_IGN);
    opt.color = isatty(STDOUT_FILENO);
    opt.multiple = argc - i > 1;
    do {
        const char *operand = i < argc ? argv[i] : (opt.recursive ? "." : "-");
        if (!strcmp(operand, "-")) grep_file(stdin, "(standard input)", false);
        else if (strlen(operand) >= sizeof(path)) {
            errno = ENAMETOOLONG;
            report(operand);
        } else {
            strcpy(path, operand);
            search(AT_FDCWD, path, 0);
        }
    } while (++i < argc && !stopped());

    for (size_t j = 0; j < npatterns; ++j) {
        if (!literal_search()) regfree(&patterns[j].regex);
        free(patterns[j].text);
    }
    free(patterns);
    if (!output_failed && (fflush(stdout) == EOF || ferror(stdout))) report("stdout");
    if (opt.quiet && found) return 0;
    return failed ? 2 : !found;
}
