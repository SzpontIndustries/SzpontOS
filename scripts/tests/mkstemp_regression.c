/* Exercise SzpontOS mkstemp(s) on a real Linux filesystem in a private directory. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int sz_mkstemp(char *);
int sz_mkstemps(char *, int);
int sz_errno;

static int attempts, collisions;
static char control[128];

/* Occupy the candidate just before the real exclusive open, independent of RNG. */
int checked_open(const char *path, int flags, ...) {
    assert(flags == (O_RDWR | O_CREAT | O_EXCL));
    va_list args;
    va_start(args, flags);
    int mode = va_arg(args, int);
    va_end(args);
    assert(mode == 0600);
    assert(++attempts <= 256);
    if (attempts <= collisions) {
        int fd = open(path, flags, mode);
        assert(fd >= 0); /* also rejects repeated candidates */
        assert(write(fd, "keep", 4) == 4);
        assert(close(fd) == 0);
        assert(strlen(path) < sizeof(control));
        strcpy(control, path);
    }
    int fd = open(path, flags, mode);
    if (fd < 0)
        sz_errno = errno;
    return fd;
}

static void check_create(const char *prefix, const char *suffix) {
    char path[128], data[4];
    snprintf(path, sizeof(path), "%sXXXXXX%s", prefix, suffix);
    attempts = 0;
    collisions = 1;
    int fd = *suffix ? sz_mkstemps(path, (int)strlen(suffix)) : sz_mkstemp(path);
    assert(fd >= 0 && attempts == 2);
    assert(strncmp(path, prefix, strlen(prefix)) == 0);
    assert(strlen(path) == strlen(prefix) + 6 + strlen(suffix));
    assert(strcmp(path + strlen(prefix) + 6, suffix) == 0);
    assert(strcmp(control, path) != 0);
    assert(write(fd, "test", 4) == 4 && close(fd) == 0);
    fd = open(control, O_RDONLY);
    assert(fd >= 0 && read(fd, data, sizeof(data)) == 4);
    assert(memcmp(data, "keep", 4) == 0 && close(fd) == 0);
}

int main(void) {
    umask(0);
    assert(mkdir("dirXXXXXX", 0700) == 0);
    check_create("dirXXXXXX/.szpontedit-", "");
    check_create(".appearance-", "");
    check_create(".terminal-", "");
    check_create("history.XXXX", "");
    check_create("_sh", "");
    check_create("dirXXXXXX/file-", ".XXXXXX.tar.gz");

    attempts = collisions = 0;
    char invalid[][32] = {"", "XXXXX", "no-marker", "XXXXXX.txt", "dirXXXXXX/file"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        sz_errno = 0;
        assert(sz_mkstemp(invalid[i]) == -1 && sz_errno == EINVAL);
    }
    char name[] = "file-XXXXXX.txt";
    int lengths[] = {-1, 3, 5, 100};
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
        sz_errno = 0;
        assert(sz_mkstemps(name, lengths[i]) == -1 && sz_errno == EINVAL);
    }
    sz_errno = 0;
    assert(sz_mkstemp(NULL) == -1 && sz_errno == EINVAL && attempts == 0);

    char missing[] = "missing/file-XXXXXX";
    assert(sz_mkstemp(missing) == -1 && sz_errno == ENOENT && attempts == 1);
    attempts = 0;
    collisions = 256;
    char full[] = "busy-XXXXXX";
    assert(sz_mkstemp(full) == -1 && sz_errno == EEXIST && attempts == 256);
    puts("PASS: libc mkstemp/mkstemps collisions, templates, suffixes and errors");
    return 0;
}
