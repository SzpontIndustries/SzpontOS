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
    bool ignore_case, invert, number, count, list, quiet;
    bool recursive, follow, color, multiple;
    char syntax, prefix;
} opt;
static bool found, failed, output_failed;

typedef struct {
    const char *text;
    size_t len;
    regex_t regex;
} Pattern;

static Pattern *patterns;
static size_t npatterns, capacity;

static void usage(void) {
    fprintf(stderr, "Usage: grep [-ivnclqHh] [-rR] [-EF] [-e pattern ...] [pattern] [file ...]\n"
                    "  -r  Search directories recursively (default: .)\n"
                    "  -R  Also follow symbolic links inside directories\n"
                    "  -E  Use extended regular expressions\n"
                    "  -F  Match fixed strings\n"
                    "  -e  Add a pattern (repeatable)\n"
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

/* Keep slices of argv until all flags (including those after -e) are known. */
static void add_patterns(char *text) {
    for (;;) {
        char *next = strchr(text, '\n');
        if (next) *next++ = '\0';
        if (npatterns == capacity) {
            capacity = capacity ? capacity * 2 : 8;
            Pattern *p = realloc(patterns, capacity * sizeof(*p));
            if (!p) {
                report("patterns");
                exit(2);
            }
            patterns = p;
        }
        patterns[npatterns++] = (Pattern){.text = text, .len = strlen(text)};
        if (!next) break;
        text = next;
    }
}

static bool literal_search(void) {
    return opt.syntax == 'F' && !opt.ignore_case;
}

static bool compile_patterns(void) {
    if (literal_search()) return true;
    int flags = REG_NOSUB | (opt.ignore_case ? REG_ICASE : 0);
    if (opt.syntax) flags |= REG_EXTENDED;
    for (size_t i = 0; i < npatterns; ++i) {
        Pattern *p = &patterns[i];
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

static int matches(const char *line, ssize_t len, const char *name, size_t number) {
    for (size_t i = 0; i < npatterns; ++i) {
        Pattern *p = &patterns[i];
        if (literal_search()) {
            if (memmem(line, len, p->text, p->len)) return 1;
            continue;
        }
        regmatch_t bounds = {0, len};
        int err = regexec(&p->regex, line, 1, &bounds, REG_STARTEND);
        if (!err) return 1;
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
    size_t size = 0, number = 0, count = 0;
    for (;;) {
        errno = 0;
        ssize_t len = getline(&line, &size, file);
        if (len < 0 || ferror(file)) {
            if (ferror(file) || !feof(file)) report(name);
            else if (opt.count && !opt.list && !opt.quiet) {
                if (prefix && printf("%s:", name) < 0) goto write_error;
                if (printf("%zu\n", count) < 0) goto write_error;
            }
            break;
        }
        ++number;
        if (len && line[len - 1] == '\n') --len;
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
    if (fstatat(parent, name, &st, follow ? 0 : AT_SYMLINK_NOFOLLOW) < 0) {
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
    int fd = openat(parent, name, flags);
    if (fd < 0) {
        report(path);
        return;
    }
    struct stat actual;
    if (fstat(fd, &actual) < 0) {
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
            case 'e':
                if (arg[1]) {
                    char *text = arg + 1;
                    arg += strlen(arg) - 1;
                    add_patterns(text);
                } else if (i < argc) add_patterns(argv[i++]);
                else {
                    usage();
                    return 2;
                }
                break;
            default:
                fprintf(stderr, "grep: invalid option -- '%c'\n", *arg);
                usage();
                return 2;
            }
        }
    }
    if (!npatterns) {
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

    if (!literal_search()) {
        for (size_t j = 0; j < npatterns; ++j) regfree(&patterns[j].regex);
    }
    free(patterns);
    if (!output_failed && (fflush(stdout) == EOF || ferror(stdout))) report("stdout");
    if (opt.quiet && found) return 0;
    return failed ? 2 : !found;
}
