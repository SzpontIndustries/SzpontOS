#pragma once
#include <sys/stat.h>
#include <unistd.h>

ssize_t read_block(int fd, void *data, size_t len);
int open_retry(int dir, const char *path, int flags);
int open_document(int root, const char *path, const struct stat *output);
char *read_manifest(const char *source, int root, const struct stat *output, int *total);
