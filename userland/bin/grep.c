/*
 * SzpontOS - POSIX grep (Pattern matching utility)
 * Inspired by FreeBSD usr.bin/grep/
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <regex.h>
#include <locale.h>

static void usage(void) {
    fprintf(stderr, "Usage: grep [-ivnclE] pattern [file ...]\n");
    fprintf(stderr, "  -i  Ignore case distinctions\n");
    fprintf(stderr, "  -v  Invert match (select non-matching lines)\n");
    fprintf(stderr, "  -n  Print line number with output lines\n");
    fprintf(stderr, "  -c  Print only a count of selected lines\n");
    fprintf(stderr, "  -l  Print only names of files with matching lines\n");
    fprintf(stderr, "  -E  Interpret pattern as an extended regular expression\n");
}

static int grep_file(FILE *f, const char *filename, regex_t *preg, bool opt_v, bool opt_n, bool opt_c, bool opt_l,
                     bool multiple_files) {
    char *line = NULL;
    size_t capacity = 0;
    ssize_t len;
    bool color = isatty(STDOUT_FILENO);
    size_t line_num = 0;
    size_t match_count = 0;

    while ((len = getline(&line, &capacity, f)) >= 0) {
        line_num++;
        if (len && line[len - 1] == '\n') --len;

        regmatch_t bounds = {0, len};
        int r = regexec(preg, line, 1, &bounds, REG_STARTEND);
        if (r != 0 && r != REG_NOMATCH) {
            char msg[128];
            regerror(r, preg, msg, sizeof(msg));
            fprintf(stderr, "grep: %s:%zu: %s\n", filename, line_num, msg);
            free(line);
            return 2;
        }
        bool match = (r == 0);
        if (opt_v)
            match = !match;

        if (match) {
            match_count++;
            if (opt_l) {
                printf("%s\n", filename);
                free(line);
                return 0;
            }
            if (!opt_c) {
                if (multiple_files) {
                    printf(color ? "\033[35m%s\033[0m:" : "%s:", filename);
                }
                if (opt_n) {
                    printf(color ? "\033[32m%zu\033[0m:" : "%zu:", line_num);
                }
                line[len] = '\n';
                size_t bytes = (size_t)len + 1;
                if (fwrite(line, 1, bytes, stdout) != bytes) {
                    perror("grep: stdout");
                    free(line);
                    return 2;
                }
            }
        }
    }

    free(line);
    if (ferror(f) || !feof(f)) {
        perror(filename);
        return 2;
    }
    if (opt_c && !opt_l) {
        if (multiple_files) {
            printf("%s:%zu\n", filename, match_count);
        } else {
            printf("%zu\n", match_count);
        }
    }
    return match_count ? 0 : 1;
}

int main(int argc, char *argv[]) {
    setlocale(LC_CTYPE, "");
    bool opt_i = false;
    bool opt_v = false;
    bool opt_n = false;
    bool opt_c = false;
    bool opt_l = false;
    bool opt_E = false;

    int opt_idx = 1;
    while (opt_idx < argc && argv[opt_idx][0] == '-' && argv[opt_idx][1] != '\0') {
        if (strcmp(argv[opt_idx], "--") == 0) {
            ++opt_idx;
            break;
        }
        if (strcmp(argv[opt_idx], "--help") == 0) {
            usage();
            return 0;
        }
        for (int j = 1; argv[opt_idx][j]; j++) {
            switch (argv[opt_idx][j]) {
            case 'i':
                opt_i = true;
                break;
            case 'v':
                opt_v = true;
                break;
            case 'n':
                opt_n = true;
                break;
            case 'c':
                opt_c = true;
                break;
            case 'l':
                opt_l = true;
                break;
            case 'E':
                opt_E = true;
                break;
            default:
                fprintf(stderr, "grep: invalid option -- '%c'\n", argv[opt_idx][j]);
                usage();
                return 2;
            }
        }
        opt_idx++;
    }

    if (opt_idx >= argc) {
        usage();
        return 2;
    }

    const char *pattern = argv[opt_idx++];
    int cflags = REG_NOSUB;
    if (opt_i)
        cflags |= REG_ICASE;
    if (opt_E)
        cflags |= REG_EXTENDED;

    regex_t preg;
    int err = regcomp(&preg, pattern, cflags);
    if (err != 0) {
        char errbuf[128];
        regerror(err, &preg, errbuf, sizeof(errbuf));
        fprintf(stderr, "grep: invalid regex '%s': %s\n", pattern, errbuf);
        return 2;
    }

    int files_start = opt_idx;
    int file_count = argc - files_start;

    int status = 1;
    if (file_count == 0) {
        status = grep_file(stdin, "(standard input)", &preg, opt_v, opt_n, opt_c, opt_l, false);
    } else {
        bool multiple = (file_count > 1);
        for (int i = files_start; i < argc; i++) {
            bool use_stdin = strcmp(argv[i], "-") == 0;
            FILE *f = use_stdin ? stdin : fopen(argv[i], "r");
            if (!f) {
                perror(argv[i]);
                status = 2;
                continue;
            }
            int result = grep_file(f, use_stdin ? "(standard input)" : argv[i], &preg,
                                   opt_v, opt_n, opt_c, opt_l, multiple);
            if (result == 2 || status == 1) status = result;
            if (!use_stdin) fclose(f);
        }
    }

    regfree(&preg);
    if (fflush(stdout) == EOF || ferror(stdout)) return 2;
    return status;
}
