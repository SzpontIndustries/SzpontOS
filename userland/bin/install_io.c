#define _POSIX_C_SOURCE 200809L
#include "install_io.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/szpont_block.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

install_target_t install_check_target(int fd, layout_t p, int disk) {
    struct stat st;
    int flags, rc;
    do flags = fcntl(fd, F_GETFL); while (flags < 0 && errno == EINTR);
    /* Some hosts append even positional writes on O_APPEND descriptors. */
    if (flags < 0 || (flags & (O_ACCMODE | O_APPEND)) != O_RDWR) return TARGET_ACCESS;
    do rc = fstat(fd, &st); while (rc < 0 && errno == EINTR);
    if (rc != 0 || !(disk ? S_ISBLK(st.st_mode) : S_ISREG(st.st_mode))) return TARGET_TYPE;
    if (disk) {
        struct szpont_blk_reserved_info info = {0};
        do rc = ioctl(fd, SZPONT_BLK_GET_RESERVED_INFO, &info); while (rc < 0 && errno == EINTR);
        if (rc != 0) return TARGET_RESERVATION;
        if (info.logical_sector_size != p.sector || info.sector_count != p.total ||
            info.capacity_bytes != p.total * p.sector) return TARGET_SIZE;
    }
    return st.st_size == (off_t)(p.total * p.sector) ? TARGET_OK : TARGET_SIZE;
}

int install_write_all(int fd, off_t at, const uint8_t *data, size_t len) {
    while (len) {
        ssize_t n = pwrite(fd, data, len, at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || (size_t)n > len) return -1;
        at += n;
        data += n;
        len -= n;
    }
    return 0;
}

int install_write_exact(int fd, off_t at, const uint8_t *data, size_t len) {
    ssize_t n;
    do n = pwrite(fd, data, len, at); while (n < 0 && errno == EINTR);
    return n >= 0 && (size_t)n == len ? 0 : -1;
}

int install_sync(int fd) {
    int rc;
    do rc = fsync(fd); while (rc < 0 && errno == EINTR);
    return rc;
}

int install_verify(int fd, off_t at, const uint8_t *data, size_t len) {
    uint8_t buf[4096];
    while (len) {
        size_t chunk = len < sizeof(buf) ? len : sizeof(buf);
        ssize_t n = pread(fd, buf, chunk, at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || (size_t)n > chunk) return -1;
        if (memcmp(buf, data, n)) return 1;
        at += n;
        data += n;
        len -= n;
    }
    return 0;
}
