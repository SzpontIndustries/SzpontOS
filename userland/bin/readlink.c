/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <stdio.h>
#include "link_paths.h"

int main(int argc, char **argv) {
    enum path_mode mode = RAW;
    int i = 1, failed = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; ++i) {
        if (!strcmp(argv[i], "--")) { ++i; break; }
        for (const char *p = argv[i] + 1; *p; ++p) {
            if (*p == 'f') mode = LAST_MISSING;
            else if (*p == 'e') mode = EXISTING;
            else if (*p == 'm') mode = MISSING;
            else goto usage;
        }
    }
    if (i == argc) goto usage;
    for (; i < argc; ++i) {
        char result[PATH_MAX];
        if (resolve_path(argv[i], mode, result)) {
            fprintf(stderr, "readlink: %s: %s\n", argv[i], strerror(errno));
            failed = 1;
        } else if (puts(result) < 0 || fflush(stdout) || ferror(stdout)) {
            fprintf(stderr, "readlink: %s: output error\n", argv[i]);
            return 1;
        }
    }
    return failed;
usage:
    fprintf(stderr, "usage: readlink [-f|-e|-m] [--] PATH...\n");
    return 2;
}
