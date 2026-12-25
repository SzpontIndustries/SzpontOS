/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <limits.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: readlink PATH\n");
        return 2;
    }
    struct stat st;
    char target[PATH_MAX + 1];
    if (lstat(argv[1], &st) != 0) {
        perror(argv[1]);
        return 1;
    }
    if (!S_ISLNK(st.st_mode)) {
        fprintf(stderr, "readlink: %s: not a symbolic link\n", argv[1]);
        return 1;
    }
    ssize_t n = readlink(argv[1], target, sizeof(target) - 1);
    if (n < 0) {
        perror(argv[1]);
        return 1;
    }
    if (n < st.st_size) {
        fprintf(stderr, "readlink: %s: incomplete target\n", argv[1]);
        return 1;
    }
    target[n] = '\0';
    return puts(target) < 0;
}
