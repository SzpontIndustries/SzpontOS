/* QEMU storage regression. Write tests run only on a marked scratch disk. */
#include <errno.h>
#include <fcntl.h>
#include <linux/szpont_block.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "../../userland/szpontinstall/install_gpt_io.h"
#include "../../userland/szpontinstall/install_ext2.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s (errno=%d)\n", __LINE__, #expr, errno); return 1; } } while (0)

static int scratch(int fd, off_t length) {
    static const char marker[] = "SZPONT-TEST-DISK";
    static unsigned char bytes[132 * 1024];
    char signature[sizeof(marker)];
    CHECK(pread(fd, signature, sizeof(signature), 0) == sizeof(signature));
    CHECK(!memcmp(signature, marker, sizeof(marker)));
    for (size_t i = 0; i < sizeof(bytes); ++i) bytes[i] = (unsigned char)(i * 37 + 11);
    off_t start = length - sizeof(bytes) - 1;
    CHECK(pwrite(fd, bytes, sizeof(bytes), start) == sizeof(bytes));
    CHECK(fsync(fd) == 0);
    memset(bytes, 0, sizeof(bytes));
    CHECK(pread(fd, bytes, sizeof(bytes), start) == sizeof(bytes));
    for (size_t i = 0; i < sizeof(bytes); ++i) CHECK(bytes[i] == (unsigned char)(i * 37 + 11));
    CHECK(pread(fd, bytes, 2, length - 1) == 1 && bytes[0] == 0);
    CHECK(pwrite(fd, "X", 1, length) == -1 && errno == ENOSPC);
    /* Reject the whole request before the syscall splits it into chunks. */
    CHECK(pwrite(fd, bytes, sizeof(bytes), length - sizeof(bytes) + 1) == -1 && errno == ENOSPC);
    CHECK(pread(fd, bytes, 2, length - 2) == 2 && bytes[1] == 0);
    return 0;
}

static int write_gpt(void) {
    static const char marker[] = "SZPONT-GPT-SCRATCH";
    static uint8_t metadata[INSTALL_GPT_MAX];
    const uint64_t bytes = 8706ULL * 1024 * 1024;
    char signature[sizeof(marker)];
    layout_t p;
    int fd = open("/dev/sda", O_RDWR), other = open("/dev/sda", O_RDWR);
    int part = open("/dev/sda1", O_RDWR);
    struct stat st;
    CHECK(fd >= 0 && other >= 0 && part >= 0);
    CHECK(!fstat(fd, &st) && S_ISBLK(st.st_mode) && st.st_size == (off_t)bytes);
    CHECK(pread(fd, signature, sizeof(signature), 0) == sizeof(signature));
    CHECK(!memcmp(signature, marker, sizeof(marker)));
    CHECK(!install_layout(512, bytes / 512, &p));
    CHECK(!install_gpt(p, metadata, sizeof(metadata), getentropy));
    CHECK(install_gpt_write(fd, p, metadata, sizeof(metadata)) == GPT_IO_INVALID_IMAGE);
    CHECK(install_gpt_write_disk(fd, p, metadata, sizeof(metadata)) == GPT_IO_RESERVATION_FAILED);
    CHECK(install_gpt_write_disk(part, p, metadata, sizeof(metadata)) == GPT_IO_RESERVATION_FAILED);
    CHECK(install_ext2_write_disk(fd, p) == EXT2_RESERVATION_FAILED);
    CHECK(install_ext2_write_disk(part, p) == EXT2_RESERVATION_FAILED);
    CHECK(!ioctl(fd, SZPONT_BLK_RESERVE, NULL));
    CHECK(install_gpt_write_disk(other, p, metadata, sizeof(metadata)) == GPT_IO_RESERVATION_FAILED);
    CHECK(install_ext2_write_disk(other, p) == EXT2_RESERVATION_FAILED);
    CHECK(install_ext2_write(fd, p) == EXT2_INVALID_TARGET);
    CHECK(!fcntl(fd, F_SETFL, O_APPEND));
    CHECK(install_gpt_write_disk(fd, p, metadata, sizeof(metadata)) == GPT_IO_INVALID_ACCESS);
    CHECK(install_ext2_write_disk(fd, p) == EXT2_INVALID_ACCESS);
    CHECK(!fcntl(fd, F_SETFL, 0));
    for (int mode = O_RDONLY; mode <= O_WRONLY; ++mode) {
        int wrong = open("/dev/sda", mode);
        CHECK(wrong >= 0 && install_gpt_write_disk(wrong, p, metadata, sizeof(metadata)) == GPT_IO_INVALID_ACCESS);
        CHECK(install_ext2_write_disk(wrong, p) == EXT2_INVALID_ACCESS);
        CHECK(!close(wrong));
    }
    layout_t wrong;
    CHECK(!install_layout(4096, bytes / 4096, &wrong));
    CHECK(!install_gpt(wrong, metadata, sizeof(metadata), getentropy));
    CHECK(install_gpt_write_disk(fd, wrong, metadata, sizeof(metadata)) == GPT_IO_GEOMETRY_MISMATCH);
    CHECK(install_ext2_write_disk(fd, wrong) == EXT2_GEOMETRY_MISMATCH);
    CHECK(!install_gpt(p, metadata, sizeof(metadata), getentropy));
    metadata[510] ^= 1;
    CHECK(install_gpt_write_disk(fd, p, metadata, sizeof(metadata)) == GPT_IO_INVALID_PLAN);
    metadata[510] ^= 1;
    int alias = dup(fd);
    CHECK(alias >= 0 && !close(fd));
    CHECK(install_gpt_write_disk(alias, p, metadata, sizeof(metadata)) == GPT_IO_OK);
    struct szpont_blk_reserved_info info;
    CHECK(!ioctl(alias, SZPONT_BLK_GET_RESERVED_INFO, &info));
    CHECK(!close(alias) && !close(other));
    CHECK(pwrite(part, marker, 1, 0) == -1 && errno == EROFS);
    CHECK(mount("/dev/sda2", "/mnt", "ext2", MS_RDONLY, NULL) == -1 && errno == EBUSY);
    CHECK(!close(part));
    puts("GPT_WRITE_PASS");
    return 0;
}

static int write_ext2(void) {
    static const char marker[] = "SZPONT-EXT2-SCRATCH";
    static uint8_t metadata[INSTALL_GPT_MAX];
    char signature[sizeof(marker)];
    layout_t p;
    CHECK(!install_layout(512, 8706ULL * 2048, &p));
    int fd = open("/dev/sda", O_RDWR);
    CHECK(fd >= 0 && !ioctl(fd, SZPONT_BLK_RESERVE, NULL));
    int alias = dup(fd);
    CHECK(alias >= 0 && !close(fd));
    size_t first = p.usable_start * p.sector, last = (p.total - p.usable_end) * p.sector;
    CHECK(pread(alias, metadata, first, 0) == (ssize_t)first);
    CHECK(pread(alias, metadata + first, last, p.usable_end * p.sector) == (ssize_t)last);
    CHECK(!install_gpt_validate(p, metadata, sizeof(metadata)));
    CHECK(pread(alias, signature, sizeof(signature), p.root_start * p.sector) == sizeof(signature));
    CHECK(!memcmp(signature, marker, sizeof(marker)));
    CHECK(install_ext2_write_disk(alias, p) == EXT2_OK);
    struct szpont_blk_reserved_info info;
    CHECK(!ioctl(alias, SZPONT_BLK_GET_RESERVED_INFO, &info));
    CHECK(!close(alias));
    puts("EXT2_WRITE_PASS");
    return 0;
}

static int reservation(void) {
    const off_t start = 1024 * 1024;
    const char marker[] = "SZPONT-TEST-DISK";
    char buf[sizeof(marker)];
    int disk = open("/dev/sda", O_RDWR), part = open("/dev/sda1", O_RDWR);
    int other = open("/dev/sdb", O_RDWR), ro = open("/dev/sda", O_RDONLY);
    CHECK(disk >= 0 && part >= 0 && other >= 0 && ro >= 0);
    CHECK(pread(disk, buf, sizeof(buf), start) == sizeof(buf) && !memcmp(buf, marker, sizeof(buf)));
    CHECK(pread(other, buf, sizeof(buf), start) == sizeof(buf) && !memcmp(buf, marker, sizeof(buf)));
    struct szpont_blk_reserved_info info = {0}, copy;
    int regular = open("/etc/passwd", O_RDONLY);
    CHECK(regular >= 0 && ioctl(regular, SZPONT_BLK_GET_RESERVED_INFO, &info) == -1 && errno == ENOTTY);
    CHECK(!close(regular));
    CHECK(ioctl(disk, SZPONT_BLK_GET_RESERVED_INFO, &info) == -1 && errno == EACCES);
    CHECK(ioctl(ro, SZPONT_BLK_GET_RESERVED_INFO, &info) == -1 && errno == EBADF);
    CHECK(ioctl(ro, SZPONT_BLK_RESERVE, NULL) == -1 && errno == EBADF);
    CHECK(ioctl(part, SZPONT_BLK_RESERVE, NULL) == -1 && errno == EINVAL);
    CHECK(!mount("/dev/sda2", "/mnt", "ext2", MS_RDONLY, NULL));
    CHECK(ioctl(disk, SZPONT_BLK_RESERVE, NULL) == -1 && errno == EBUSY);
    CHECK(!umount("/mnt"));
    CHECK(!ioctl(disk, SZPONT_BLK_RESERVE, NULL));
    CHECK(ioctl(part, SZPONT_BLK_GET_RESERVED_INFO, &info) == -1 && errno == EINVAL);
    CHECK(ioctl(disk, SZPONT_BLK_GET_RESERVED_INFO, (void *)UINTPTR_MAX) == -1 && errno == EFAULT);
    CHECK(!ioctl(disk, SZPONT_BLK_GET_RESERVED_INFO, &info));
    printf("RESERVED_INFO %llu %llu %llu\n", (unsigned long long)info.logical_sector_size,
           (unsigned long long)info.sector_count, (unsigned long long)info.capacity_bytes);
    CHECK(mount("/dev/sda2", "/mnt", "ext2", MS_RDONLY, NULL) == -1 && errno == EBUSY);
    CHECK(write(part, marker, 1) == -1 && errno == EBUSY);
    CHECK(pwrite(part, marker, 1, 0) == -1 && errno == EBUSY);
    CHECK(pwrite(other, marker, 1, start) == 1 && !fsync(other));
    int alias = dup(disk);
    CHECK(alias >= 0 && !close(disk));
    CHECK(ioctl(disk, SZPONT_BLK_GET_RESERVED_INFO, &copy) == -1 && errno == EBADF);
    CHECK(!ioctl(alias, SZPONT_BLK_GET_RESERVED_INFO, &copy) && !memcmp(&copy, &info, sizeof(info)));
    int reused = open("/dev/sda", O_RDWR);
    CHECK(reused == disk && ioctl(reused, SZPONT_BLK_RESERVE, NULL) == -1 && errno == EBUSY);
    CHECK(ioctl(reused, SZPONT_BLK_GET_RESERVED_INFO, &copy) == -1 && errno == EACCES);
    CHECK(pwrite(reused, marker, 1, start) == -1 && errno == EBUSY);
    CHECK(lseek(alias, start, SEEK_SET) == start && write(alias, marker, 1) == 1);

    /* The child holds the only owner reference after the parent's close. */
    int gate[2], status;
    CHECK(!pipe(gate));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(gate[1]);
        if (read(gate[0], buf, 1) != 1 || pwrite(alias, marker, 1, start) != 1 || fsync(alias)) _exit(1);
        memset(&copy, 0, sizeof(copy));
        if (ioctl(alias, SZPONT_BLK_GET_RESERVED_INFO, &copy) || memcmp(&copy, &info, sizeof(info))) _exit(3);
        if (setuid(1000) || ioctl(other, SZPONT_BLK_RESERVE, NULL) != -1 || errno != EPERM) _exit(2);
        _exit(0);
    }
    CHECK(!close(alias) && !close(gate[0]));
    CHECK(ioctl(reused, SZPONT_BLK_RESERVE, NULL) == -1 && errno == EBUSY);
    CHECK(write(gate[1], "x", 1) == 1 && !close(gate[1]));
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(ioctl(reused, SZPONT_BLK_GET_RESERVED_INFO, &copy) == -1 && errno == EACCES);
    CHECK(!ioctl(reused, SZPONT_BLK_RESERVE, NULL));
    CHECK(!ioctl(reused, SZPONT_BLK_GET_RESERVED_INFO, &copy) && !close(reused));
    CHECK(!mount("/dev/sda2", "/mnt", "ext2", MS_RDONLY, NULL) && !umount("/mnt"));
    CHECK(!close(part) && !close(ro) && !close(other));
    puts("RESERVATION_PASS");
    return 0;
}

static int partition(int argc, char **argv) {
    CHECK(argc == 7);
    size_t sector = (size_t)atoi(argv[5]);
    CHECK(sector == 512 || sector == 4096);
    off_t start = (off_t)strtoull(argv[6], NULL, 10) * sector;
    int part = open(argv[2], O_RDWR), neighbor = open(argv[3], O_RDWR), disk = open(argv[4], O_RDWR);
    struct stat st;
    CHECK(part >= 0 && neighbor >= 0 && disk >= 0);
    CHECK(fstat(part, &st) == 0 && S_ISBLK(st.st_mode) && st.st_size == 8 * 1024 * 1024);
    CHECK(scratch(part, st.st_size) == 0);
    unsigned char bytes[4096], readback[4096], original[4096];
    CHECK(pread(neighbor, original, sector, 0) == (ssize_t)sector);
    /* Both endpoints are translated relative to the partition, including 4Kn. */
    for (unsigned end = 0; end < 2; ++end) {
        off_t offset = end ? st.st_size - sector : 0;
        memset(bytes, end ? 0x5a : 0xa5, sector);
        CHECK(pwrite(part, bytes, sector, offset) == (ssize_t)sector);
        CHECK(pread(disk, readback, sector, start + offset) == (ssize_t)sector);
        CHECK(!memcmp(bytes, readback, sector));
    }
    CHECK(pwrite(part, bytes, 2, st.st_size - 1) == -1 && errno == ENOSPC);
    CHECK(pread(neighbor, readback, sector, 0) == (ssize_t)sector && !memcmp(original, readback, sector));
    CHECK(fsync(part) == 0);

    /* Raw descriptors opened before mount must respect its physical range. */
    CHECK(mount(argv[3], "/mnt", "ext2", MS_RDONLY, NULL) == 0);
    CHECK(pwrite(neighbor, original, sector, 0) == -1 && errno == EBUSY);
    char attr[128], text[64];
    snprintf(attr, sizeof(attr), "/sys/class/block/%s/start", strrchr(argv[3], '/') + 1);
    int fd = open(attr, O_RDONLY);
    CHECK(fd >= 0);
    ssize_t n = read(fd, text, sizeof(text) - 1);
    CHECK(n > 0 && close(fd) == 0);
    text[n] = 0;
    /* SysFS start uses 512-byte units even when logical sectors are 4 KiB. */
    off_t neighbor_start = (off_t)strtoull(text, NULL, 10) * 512;
    CHECK(pwrite(disk, original, sector, neighbor_start) == -1 && errno == EBUSY);
    CHECK(pwrite(disk, bytes, 2, neighbor_start - 1) == -1 && errno == EBUSY);
    CHECK(mount(argv[4], "/home", "ext2", MS_RDONLY, NULL) == -1 && errno == EBUSY);
    CHECK(pwrite(part, bytes, sector, 0) == (ssize_t)sector);
    CHECK(umount("/mnt") == 0);
    CHECK(pwrite(neighbor, original, sector, 0) == (ssize_t)sector);
    CHECK(fsync(neighbor) == 0);
    CHECK(close(part) == 0 && close(neighbor) == 0 && close(disk) == 0);
    puts("PARTITIONCHECK_PASS");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && (!strcmp(argv[1], "prepare-busy") || !strcmp(argv[1], "prepare-user"))) {
        const char marker[] = "SZPONT-TEST-DISK";
        char buf[sizeof(marker)];
        int fd = open("/dev/sda", O_RDWR);
        CHECK(fd >= 0 && pread(fd, buf, sizeof(buf), 1024 * 1024) == sizeof(buf));
        CHECK(!memcmp(buf, marker, sizeof(marker)));
        /* The installer's independent open must not inherit ownership. */
        CHECK(!ioctl(fd, SZPONT_BLK_RESERVE, NULL));
        if (!strcmp(argv[1], "prepare-user")) CHECK(!setuid(1000));
        CHECK(execl("/usr/bin/szpontinstall", "szpontinstall", "--prepare-disk", "--disk",
                    "/dev/sda", "--confirm-erase", "/dev/sda", (char *)NULL) != -1);
    }
    if (argc == 2 && !strcmp(argv[1], "write-gpt")) return write_gpt();
    if (argc == 2 && !strcmp(argv[1], "write-ext2")) return write_ext2();
    if (argc == 2 && !strcmp(argv[1], "reserve")) return reservation();
    if (argc == 2 && !strcmp(argv[1], "freeze")) {
        int fd = open("/etc/persist.txt", O_WRONLY);
        CHECK(fd >= 0);
        CHECK(mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0);
        CHECK(pwrite(fd, "X", 1, 0) == -1 && errno == EROFS);
        CHECK(fchmod(fd, 0600) == -1 && errno == EROFS);
        CHECK(open("/etc/should-not-exist", O_WRONLY | O_CREAT, 0600) == -1 && errno == EROFS);
        CHECK(close(fd) == 0);
        puts("ROOT_FREEZE_PASS");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "partition")) return partition(argc, argv);
    if (argc == 3 && !strcmp(argv[1], "readonly")) {
        int fd = open(argv[2], O_RDWR);
        CHECK(fd >= 0);
        CHECK(pwrite(fd, "X", 1, 0) == -1 && errno == EROFS);
        CHECK(close(fd) == 0);
        puts("READONLYCHECK_PASS");
        return 0;
    }
    CHECK(argc == 4);
    off_t length = (off_t)atoi(argv[2]) * 1024 * 1024;
    int block_size = atoi(argv[3]);
    int disk = open(argv[1], block_size ? O_RDONLY : O_RDWR);
    struct stat st;
    CHECK(disk >= 0 && fstat(disk, &st) == 0 && S_ISBLK(st.st_mode) && st.st_size == length);
    char byte;
    CHECK(pread(disk, &byte, 1, length - 1) == 1);
    CHECK(pread(disk, &byte, 1, length) == 0);
    if (!block_size) {
        CHECK(scratch(disk, length) == 0);
    } else {
        struct statfs fs, by_fd;
        int fd = open("/mnt/test.txt", O_RDONLY);
        CHECK(fd >= 0 && fstatfs(fd, &by_fd) == 0);
        CHECK(statfs("/mnt", &fs) == 0 && memcmp(&fs, &by_fd, sizeof(fs)) == 0);
        CHECK(fs.f_type == 0xef53 && (fs.f_flags & ST_RDONLY));
        CHECK(fs.f_bsize == (uint64_t)block_size && fs.f_blocks * fs.f_bsize == (uint64_t)length);
        CHECK(fs.f_bavail <= fs.f_bfree && fs.f_bfree < fs.f_blocks && fs.f_ffree < fs.f_files);
        CHECK(close(fd) == 0);
        CHECK(open("/mnt/test.txt", O_WRONLY | O_TRUNC) == -1 && errno == EROFS);
        CHECK(mkdir("/mnt/read-only", 0700) == -1 && errno == EROFS);
        CHECK(stat("/mnt/szpont", &st) == 0 && st.st_uid == 1000);
        CHECK(stat("/mnt/user", &st) == 0 && st.st_uid == 1001);
        CHECK(statfs("/mnt/not-present", &fs) == -1 && errno == ENOENT);
    }
    CHECK(close(disk) == 0);
    puts("BLOCKCHECK_PASS");
    return 0;
}
