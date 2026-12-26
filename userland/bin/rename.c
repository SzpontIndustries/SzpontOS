/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RETRY(call) ({ int rc_; do { rc_ = (call); } while (rc_ < 0 && errno == EINTR); rc_; })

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
    /* Keep one snapshot across lookup, source writeback and publication. */
    unsigned long epoch = szpont_tree_epoch();
    int dir = RETRY(open(parent, O_RDONLY | O_DIRECTORY));
    if (dir < 0) perror("rename: open directory");
    free(parent);
    if (dir < 0) return 1;

    int failed = 1, published = 0, file = -1;
    file_version_t directory, source, target;
    const file_version_t *expected = &target;
    struct stat st;
    if (RETRY(fversion(dir, &directory)) < 0) {
        perror("rename: directory version");
        goto out;
    }
    file = RETRY(openat(dir, old + prefix, O_RDONLY | O_NOFOLLOW | O_NONBLOCK));
    if (file < 0) {
        perror("rename: open source");
        goto out;
    }
    if (RETRY(fstat(file, &st)) < 0) {
        perror("rename: stat source");
        goto out;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "rename: source is not a regular file\n");
        goto out;
    }
    if (RETRY(fversion(file, &source)) < 0) {
        perror("rename: source version");
        goto out;
    }
    if (RETRY(szpont_lversion(new, &target)) < 0) {
        if (errno != ENOENT) {
            perror("rename: target version");
            goto out;
        }
        expected = NULL; /* Require absence atomically, even after EINTR. */
    }
    if (RETRY(fsync(file)) < 0) {
        perror("rename: fsync source");
        goto out;
    }
    if (RETRY(szpont_publish_sibling(old, new, &source, expected, &directory, epoch)) < 0) {
        if (errno == EAGAIN || errno == EEXIST || errno == ENOENT || errno == ENOTDIR || errno == ELOOP)
            perror("rename: conflict before publication");
        else
            perror("rename: publish");
        goto out;
    }
    published = 1;
    if (RETRY(fsync(dir)) < 0) {
        perror("rename: fsync directory");
        goto out;
    }
    failed = 0;

out:
    /* close consumes the descriptor even when it reports an error. */
    if (file >= 0 && close(file) < 0) {
        perror("rename: close source");
        failed = 1;
    }
    if (close(dir) < 0) {
        perror("rename: close directory");
        failed = 1;
    }
    if (published && failed)
        fprintf(stderr, "rename: published, but durability unconfirmed; do not retry rename\n");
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
