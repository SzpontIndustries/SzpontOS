#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/statfs.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

int homecheck_main(int argc, char **argv);

static unsigned fchown_calls;

int __wrap_setuid(uid_t uid) { return uid == 1000 ? 0 : (errno = EPERM, -1); }
int __wrap_setgid(gid_t gid) { return gid == 1000 ? 0 : (errno = EPERM, -1); }
uid_t __wrap_getuid(void) { return 1000; }
uid_t __wrap_geteuid(void) { return 1000; }
gid_t __wrap_getgid(void) { return 1000; }
gid_t __wrap_getegid(void) { return 1000; }

int __wrap_fchown(int fd, uid_t uid, gid_t gid) {
    (void)fd;
    (void)uid;
    (void)gid;
    ++fchown_calls;
    errno = EPERM;
    return -1;
}

int __real_fstat(int fd, struct stat *buf);

int __wrap_fstat(int fd, struct stat *buf) {
    int result = __real_fstat(fd, buf);
    if (result == 0) {
        buf->st_uid = 1000;
        buf->st_gid = 1000;
    }
    return result;
}

int __wrap_statfs(const char *path, struct statfs *buf) {
    (void)path;
    memset(buf, 0, sizeof(*buf));
    buf->f_type = 0xef53;
    return 0;
}

int main(int argc, char **argv) {
    int status = homecheck_main(argc, argv);
    if (fchown_calls != 0) {
        fprintf(stderr, "homecheck host regression: fchown was called %u times\n", fchown_calls);
        return 1;
    }
    return status;
}
