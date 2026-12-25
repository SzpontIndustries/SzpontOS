/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int durable_rename(const char *old, const char *new) {
    const char *src = strrchr(old, '/');
    const char *dst = strrchr(new, '/');
    size_t prefix = src ? (size_t)(src + 1 - old) : 0;
    if (prefix != (dst ? (size_t)(dst + 1 - new) : 0) ||
        strncmp(old, new, prefix) || !old[prefix] || !new[prefix]) {
        fprintf(stderr, "rename --fsync: expected files in the same directory\n");
        return 2;
    }

    char *parent = prefix > 1 ? strndup(old, prefix - 1) : strdup(prefix ? "/" : ".");
    if (!parent) {
        perror("rename: directory path");
        return 1;
    }
    int dir = open(parent, O_RDONLY | O_DIRECTORY);
    if (dir < 0) perror("rename: open directory");
    free(parent);
    if (dir < 0) return 1;

    int failed = 1;
    int file = open(old, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (file < 0) {
        perror("rename: open source");
    } else {
        struct stat st;
        if (fstat(file, &st) < 0) perror("rename: stat source");
        else if (!S_ISREG(st.st_mode)) fprintf(stderr, "rename: source is not a regular file\n");
        else if (fsync(file) < 0) perror("rename: fsync source");
        else failed = 0;
        if (close(file) < 0) {
            perror("rename: close source");
            failed = 1;
        }
    }
    if (!failed && rename(old, new) < 0) {
        perror("rename: replace");
        failed = 1;
    }
    if (!failed && fsync(dir) < 0) {
        perror("rename: fsync directory");
        failed = 1;
    }
    if (close(dir) < 0) {
        perror("rename: close directory");
        failed = 1;
    }
    return failed;
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "--fsync"))
        return durable_rename(argv[2], argv[3]);
    if (argc != 3) {
        fprintf(stderr, "usage: rename [--fsync] OLD NEW\n");
        return 2;
    }
    if (rename(argv[1], argv[2]) != 0) {
        perror("rename");
        return 1;
    }
    return 0;
}
