#ifndef SZPONT_ACCOUNT_LOCK_H
#define SZPONT_ACCOUNT_LOCK_H
#include <SzpontAccounts/install_accounts.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

/* sudoers is root-owned and is never replaced by an account transaction. */
static inline int account_lock(int operation) {
    int fd = open("/etc/sudoers", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_uid && !(st.st_mode & 0022) &&
        !flock(fd, operation) && (operation == LOCK_EX ||
        (lstat(ACCOUNT_JOURNAL, &st) && errno == ENOENT))) return fd;
    close(fd);
    return -1;
}

#ifdef __cplusplus
}
#endif
#endif
