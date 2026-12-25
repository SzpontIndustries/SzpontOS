#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define SIZE (5U * 1024U * 1024U)
#define CHUNK (128U * 1024U)
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "ext2writecheck line %d: %s (errno=%d)\n", __LINE__, #expr, errno); return 1; } } while (0)

static unsigned char data[CHUNK];

static void fill(off_t base, size_t length) {
    for (size_t i = 0; i < length; ++i)
        data[i] = (unsigned char)(((unsigned long long)base + i) * 37U + 11U);
}

static int retry_writeback(void) {
    /* blkdebug rejects the first write of this file's existing data block. */
    int fd = open("/home/szpont.txt", O_RDWR);
    CHECK(fd >= 0 && pwrite(fd, "retry", 5, 0) == 5);
    CHECK(fsync(fd) == -1 && errno == EIO);
    CHECK(pread(fd, data, 5, 0) == 5 && !memcmp(data, "retry", 5));
    CHECK(fdatasync(fd) == 0 && close(fd) == 0);
    puts("WRITEBACK_RETRY_PASS");
    return 0;
}

static const char retry_path[] = "/home/szpont/rename-check/retry.txt";
static const char payload[] = "fsync-recovered\n";

static int check_retry_file(int fd, ino_t ino) {
    struct stat st, named;
    CHECK(!fstat(fd, &st) && !stat(retry_path, &named));
    CHECK(st.st_ino == ino && named.st_ino == ino && st.st_nlink == 1);
    CHECK(S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0600 && !st.st_uid && !st.st_gid);
    CHECK(st.st_size == sizeof(payload) - 1 && pread(fd, data, sizeof(payload), 0) == st.st_size);
    CHECK(!memcmp(data, payload, sizeof(payload) - 1));
    DIR *dir = opendir("/home/szpont/rename-check");
    CHECK(dir);
    int found = 0;
    struct dirent *entry;
    errno = 0;
    while ((entry = readdir(dir))) {
        CHECK(strncmp(entry->d_name, ".szpontedit-", 12) && strcmp(entry->d_name, "document.tmp"));
        if (!strcmp(entry->d_name, "retry.txt")) ++found;
    }
    CHECK(!errno && !closedir(dir) && found == 1);
    return 0;
}

static int retry_flush(int create) {
    int fd = open(retry_path, create ? O_CREAT | O_EXCL | O_RDWR : O_RDONLY, 0600);
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st));
    if (create) {
        CHECK(write(fd, payload, sizeof(payload) - 1) == sizeof(payload) - 1);
        for (int attempt = 1; attempt <= 2; ++attempt) {
            errno = 0;
            CHECK(fsync(fd) == -1 && errno == EIO);
            CHECK(!check_retry_file(fd, st.st_ino));
            printf("FSYNC_EIO attempt=%d inode=%lu\n", attempt, (unsigned long)st.st_ino);
        }
        /* The host releases blkdebug before sending this newline. */
        char ack;
        CHECK(!fflush(stdout) && read(STDIN_FILENO, &ack, 1) == 1 && ack == '\n');
        CHECK(!fsync(fd));
    }
    CHECK(!check_retry_file(fd, st.st_ino) && !close(fd));
    printf("FSYNC_RECOVERED inode=%lu\n", (unsigned long)st.st_ino);
    return 0;
}

static void *append_records(void *arg) {
    int fd = *(int *)arg;
    char record[8], first;
    memset(record, fd, sizeof(record));
    for (int i = 0; i < 32; i++) {
        if (write(fd, record, sizeof(record)) != sizeof(record) || pread(fd, &first, 1, 0) != 1)
            return arg;
    }
    return NULL;
}

static int check_links(const char *path, const char *other) {
    int a = open(path, O_CREAT | O_APPEND | O_RDWR, 0640);
    CHECK(a >= 0 && !link(path, other));
    int b = open(other, O_APPEND | O_RDWR);
    CHECK(b >= 0 && !rename(path, other));
    struct stat st;
    CHECK(!stat(path, &st) && st.st_nlink == 2);
    CHECK(rename(path, "/tmp/foreign") == -1 && errno == EXDEV);
    CHECK(link(path, "/tmp/foreign") == -1 && errno == EXDEV);
    pthread_t worker;
    void *result;
    CHECK(!pthread_create(&worker, NULL, append_records, &a));
    CHECK(!append_records(&b));
    CHECK(!pthread_join(worker, &result) && !result);
    CHECK(!fstat(a, &st) && st.st_size == 512 && st.st_nlink == 2);
    CHECK(pread(b, data, 512, 0) == 512);
    int seen = 0;
    for (int i = 0; i < 512; i += 8) {
        CHECK(data[i] == a || data[i] == b);
        if (data[i] == a) seen++;
        for (int j = 1; j < 8; ++j) CHECK(data[i + j] == data[i]);
    }
    CHECK(seen == 32);
    CHECK(!unlink(path) && !unlink(other));
    CHECK(!fstat(a, &st) && !st.st_nlink && st.st_size == 512);
    CHECK(!close(a) && pread(b, data, 512, 0) == 512 && !close(b));
    CHECK(!symlink("test.txt", path));
    a = open(path, O_RDONLY);
    CHECK(a >= 0 && read(a, data, 5) == 5 && !memcmp(data, "Witaj", 5) && !close(a));
    CHECK(!unlink(path));
    const char *long_link = "long-symbolic-link-to-a-file-which-needs-an-allocated-data-block.txt";
    CHECK(!symlink(long_link, path));
    CHECK(readlink(path, (char *)data, 128) == (ssize_t)strlen(long_link) && !memcmp(data, long_link, strlen(long_link)));
    CHECK(!unlink(path));
    CHECK(!mkdir(path, 0755) && !mkdir(other, 0755));
    CHECK(!mkdir("/mnt/.ext2-writecheck/child", 0755));
    CHECK(rename(path, "/mnt/.ext2-writecheck/child/loop") == -1 && errno == EINVAL);
    CHECK(!rename("/mnt/.ext2-writecheck/child", other));
    CHECK(!rmdir(path) && !rmdir(other));
    return 0;
}

static int check_enospc(int fd, off_t offset, off_t size, size_t available) {
    struct statfs fs;
    struct stat st;
    CHECK(!fstatfs(fd, &fs) && fs.f_bfree == available);
    for (int i = 0; i < 2; ++i) {
        CHECK(pwrite(fd, "X", 1, offset) == -1 && errno == ENOSPC);
        CHECK(!fstatfs(fd, &fs) && fs.f_bfree == available);
        CHECK(!fstat(fd, &st) && st.st_size == size);
        CHECK(pread(fd, data, 1, size) == 0);
    }
    return 0;
}

static int check_indirect(int single, int doubly, int reserve, size_t bs) {
    off_t first = 12 * bs;
    off_t second = first + (bs / 4) * bs;
    off_t sibling = second + (bs / 4) * bs;
    struct statfs fs;
    struct stat st;

    /* Consume any remainder too small for the fill file's next branch.
     * The reserve stays entirely within the twelve direct blocks. */
    CHECK(!fstatfs(reserve, &fs) && fs.f_bfree < 3);
    size_t tail = fs.f_bfree * bs;
    if (tail) CHECK(write(reserve, data, tail) == (ssize_t)tail);
    CHECK(!ftruncate(reserve, 6 * bs));
    CHECK(!fstatfs(single, &fs) && fs.f_bfree == 2);
    CHECK(pwrite(single, "AB", 2, first - 1) == 1);
    CHECK(!fstatfs(single, &fs) && fs.f_bfree == 1);
    CHECK(!fstat(single, &st) && st.st_size == first);
    CHECK(!check_enospc(single, first, first, 1));
    CHECK(pread(single, data, 2, first - 1) == 1 && data[0] == 'A');
    CHECK(!ftruncate(reserve, 5 * bs));
    CHECK(pwrite(single, "B", 1, first) == 1);
    CHECK(pread(single, data, 2, first - 1) == 2 && !memcmp(data, "AB", 2));

    CHECK(!ftruncate(reserve, 4 * bs));
    CHECK(!check_enospc(doubly, second, 1, 1));
    CHECK(!ftruncate(reserve, 3 * bs));
    CHECK(!check_enospc(doubly, second, 1, 2));
    CHECK(pread(doubly, data, 1, 0) == 1 && data[0] == 'D');
    CHECK(!ftruncate(reserve, 2 * bs));
    CHECK(pwrite(doubly, "E", 1, second) == 1);
    CHECK(pread(doubly, data, 1, second) == 1 && data[0] == 'E');

    /* The root now belongs to a successful write; only the leaf is new. */
    CHECK(!ftruncate(reserve, bs));
    CHECK(!check_enospc(doubly, sibling, second + 1, 1));
    CHECK(pread(doubly, data, 1, second) == 1 && data[0] == 'E');
    CHECK(!ftruncate(reserve, 0));
    CHECK(pwrite(doubly, "F", 1, sibling) == 1);
    CHECK(!fstatfs(doubly, &fs) && !fs.f_bfree);
    CHECK(pread(doubly, data, 1, sibling) == 1 && data[0] == 'F');
    CHECK(pread(doubly, data, 1, second) == 1 && data[0] == 'E');
    CHECK(pread(doubly, data, 1, 0) == 1 && data[0] == 'D');
    return 0;
}

static const char document[] = "/mnt/recovered.txt";
static const char temporary[] = "/mnt/.recovered.tmp";
static const char original[] = "Original document before ENOSPC\n";
static char replacement[8193];

static int check_document(const char *path, ino_t ino, const char *expected, size_t length) {
    struct stat st;
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0 && !fstat(fd, &st) && st.st_ino == ino);
    CHECK(S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0640 && st.st_size == (off_t)length);
    CHECK(read(fd, data, length) == (ssize_t)length && !memcmp(data, expected, length));
    CHECK(!close(fd));
    return 0;
}

static int prepare_document(struct stat *old) {
    int doc = open(document, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(doc >= 0 && write(doc, original, sizeof(original) - 1) == sizeof(original) - 1);
    CHECK(!fchmod(doc, 0640) && !fsync(doc) && !fstat(doc, old) && !close(doc));
    for (size_t i = 0; i < sizeof(replacement) - 1; ++i)
        replacement[i] = 'A' + i / 1024;
    replacement[sizeof(replacement) - 1] = '\n';
    return 0;
}

static int retry_document(ino_t ino) {
    struct stat st;
    int directory = open("/mnt", O_RDONLY | O_DIRECTORY);
    CHECK(directory >= 0);
    int fd = open(temporary, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(fd >= 0 && write(fd, replacement, sizeof(replacement)) == sizeof(replacement));
    CHECK(!fchmod(fd, 0640) && !fstat(fd, &st) && st.st_ino != ino);
    CHECK(!fsync(fd) && !close(fd));
    CHECK(!rename(temporary, document) && !fsync(directory) && !close(directory));
    CHECK(!check_document(document, st.st_ino, replacement, sizeof(replacement)));
    CHECK(stat(temporary, &st) == -1 && errno == ENOENT);
    return 0;
}

static int fill_inodes(void) {
    struct statfs initial, full, fs;
    struct stat old, st;
    CHECK(!statfs("/mnt", &initial) && initial.f_type == 0xef53);
    CHECK(initial.f_ffree > 1 && initial.f_ffree <= 32);
    CHECK(!prepare_document(&old));

    /* Short names keep all entries in the existing root directory block. */
    char path[32];
    unsigned count = initial.f_ffree - 1;
    for (unsigned i = 0; i < count; ++i) {
        snprintf(path, sizeof(path), "/mnt/i%u", i);
        int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
        CHECK(fd >= 0 && !close(fd));
    }
    CHECK(!statfs("/mnt", &full) && !full.f_ffree && full.f_bavail > 0);
    CHECK(full.f_bfree + 1 == initial.f_bfree);
    errno = 0;
    CHECK(open(temporary, O_CREAT | O_EXCL | O_WRONLY, 0600) == -1 && errno == ENOSPC);
    CHECK(stat(temporary, &st) == -1 && errno == ENOENT);
    CHECK(!check_document(document, old.st_ino, original, sizeof(original) - 1));
    CHECK(!statfs("/mnt", &fs) && !fs.f_ffree && fs.f_bfree == full.f_bfree);

    struct stat released;
    CHECK(!stat("/mnt/i0", &released) && !unlink("/mnt/i0"));
    CHECK(!statfs("/mnt", &fs) && fs.f_ffree == 1 && fs.f_bfree == full.f_bfree);
    CHECK(!retry_document(old.st_ino));
    CHECK(!stat(document, &st) && st.st_ino == released.st_ino);
    for (unsigned i = 1; i < count; ++i) {
        snprintf(path, sizeof(path), "/mnt/i%u", i);
        CHECK(!unlink(path));
    }
    CHECK(!statfs("/mnt", &fs) && fs.f_ffree + 1 == initial.f_ffree);
    size_t bs = initial.f_bsize;
    CHECK(bs && fs.f_bfree + (sizeof(replacement) + bs - 1) / bs == initial.f_bfree);
    puts("EXT2_INODE_ENOSPC_PASS");
    return 0;
}

static int recover_document(int reserve, size_t bs, ino_t ino) {
    struct statfs before, after;
    struct stat st;

    /* Reclaim the only free block, then release it again for the save. */
    off_t last = sizeof(replacement) - 1;
    CHECK(!check_enospc(reserve, last + bs, sizeof(replacement), 0));
    CHECK(!ftruncate(reserve, last));
    CHECK(!fstatfs(reserve, &before) && before.f_bfree == 1);
    CHECK(pwrite(reserve, "R", 1, last) == 1);
    CHECK(!fstatfs(reserve, &after) && !after.f_bfree);
    CHECK(pread(reserve, data, 1, last) == 1 && data[0] == 'R');
    CHECK(!ftruncate(reserve, sizeof(replacement) - bs));
    CHECK(!fstatfs(reserve, &before) && before.f_bfree == 1);
    int fd = open(temporary, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    ssize_t n = write(fd, replacement, sizeof(replacement));
    CHECK(n == (ssize_t)bs);
    size_t left = sizeof(replacement) - n;
    errno = 0;
    CHECK(write(fd, replacement + n, left) == -1 && errno == ENOSPC);
    CHECK(!fstatfs(fd, &after) && !after.f_bfree);
    CHECK(!fstat(fd, &st) && st.st_size == n);
    CHECK(pread(fd, data, n, 0) == n && !memcmp(data, replacement, n));
    CHECK(!close(fd) && !unlink(temporary));
    CHECK(stat(temporary, &st) == -1 && errno == ENOENT);
    CHECK(!check_document(document, ino, original, sizeof(original) - 1));
    CHECK(!fstatfs(reserve, &after) && after.f_bfree == before.f_bfree && after.f_ffree == before.f_ffree);

    CHECK(!ftruncate(reserve, 0));
    return retry_document(ino);
}

static int fill_disk(void) {
    struct statfs initial;
    CHECK(!statfs("/mnt", &initial) && initial.f_type == 0xef53);
    const char *path = "/mnt/.fill";
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    int single = open("/mnt/.single", O_RDWR | O_CREAT | O_EXCL, 0600);
    int doubly = open("/mnt/.double", O_RDWR | O_CREAT | O_EXCL, 0600);
    int reserve = open("/mnt/.reserve", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && single >= 0 && doubly >= 0 && reserve >= 0);
    struct statfs fs;
    CHECK(!fstatfs(fd, &fs));
    size_t free_blocks = fs.f_bfree;
    size_t bs = fs.f_bsize;
    CHECK(bs == 1024 || bs == 4096);
    int spare = open("/mnt/.save-reserve", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(spare >= 0 && write(spare, data, sizeof(replacement)) == sizeof(replacement));
    struct stat old;
    CHECK(!prepare_document(&old));
    /* Reserve directory space while the volume can still grow. */
    int slot = open(temporary, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(slot >= 0 && !close(slot) && !unlink(temporary));
    CHECK(write(reserve, data, 8 * bs) == (ssize_t)(8 * bs));
    CHECK(write(doubly, "D", 1) == 1);
    size_t bytes = 0;
    for (;;) {
        fill(bytes, CHUNK);
        ssize_t n = write(fd, data, CHUNK);
        if (n < 0) { CHECK(errno == ENOSPC); break; }
        CHECK(n > 0);
        bytes += n;
        CHECK(bytes <= free_blocks * fs.f_bsize);
    }
    struct stat st;
    CHECK(!fstat(fd, &st) && (size_t)st.st_size == bytes && bytes > SIZE);
    CHECK(!check_indirect(single, doubly, reserve, bs));
    CHECK(!recover_document(spare, bs, old.st_ino));
    CHECK(!close(spare) && !unlink("/mnt/.save-reserve"));
    CHECK(pread(fd, data, 1, bytes - 1) == 1 && data[0] == (unsigned char)((bytes - 1) * 37 + 11));
    CHECK(!ftruncate(single, 0) && !ftruncate(doubly, 0));
    CHECK(!close(single) && !close(doubly) && !close(reserve));
    CHECK(!unlink("/mnt/.single") && !unlink("/mnt/.double") && !unlink("/mnt/.reserve"));
    CHECK(!ftruncate(fd, 0) && !fsync(fd));
    CHECK(!close(fd) && !unlink(path));
    /* Only the replacement remains, entirely in direct blocks. */
    CHECK(!statfs("/mnt", &fs) && fs.f_bfree + (sizeof(replacement) + bs - 1) / bs == initial.f_bfree);
    CHECK(fs.f_ffree + 1 == initial.f_ffree);
    puts("EXT2_ATOMIC_ENOSPC_PASS");
    puts("EXT2_FULL_PASS");
    return 0;
}

static int replacement_sample(int series) {
    struct statfs fs;
    sync();
    CHECK(!statfs("/home/szpont", &fs) && fs.f_type == 0xef53);
    printf("EXT2_REPLACE series=%d blocks=%lu inodes=%lu\n", series, fs.f_bfree, fs.f_ffree);
    return 0;
}

static int replace_document(void) {
    const char *dir = "/home/szpont/rename-check";
    const char *path = "/home/szpont/rename-check/document.txt";
    const char *temp = "/home/szpont/rename-check/document.tmp";
    CHECK(!replacement_sample(0));
    CHECK(!mkdir(dir, 0700));
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(fd >= 0 && !close(fd));
    int directory = open(dir, O_RDONLY | O_DIRECTORY);
    CHECK(directory >= 0);

    /* Warm both directory slots, then repeat the same allocation pattern.
       Alternate indirect and direct blocks, ending each series at 8193 bytes. */
    for (int series = 1; series <= 4; ++series) {
        for (int i = 0; i < 6; ++i) {
            size_t size = i % 2 ? 8193 : 65537;
            memset(data, 'A' + (series - 1) * 6 + i, size);
            fd = open(temp, O_CREAT | O_EXCL | O_WRONLY, 0600);
            CHECK(fd >= 0 && write(fd, data, size) == (ssize_t)size);
            CHECK(!fsync(fd) && !close(fd));
            CHECK(!rename(temp, path) && !fsync(directory));
        }
        struct stat st;
        CHECK(!stat(path, &st) && st.st_size == 8193);
        CHECK(stat(temp, &st) == -1 && errno == ENOENT);
        CHECK(!replacement_sample(series));
    }
    CHECK(!close(directory));
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "flush-retry")) return retry_flush(1);
    if (argc == 2 && !strcmp(argv[1], "flush-check")) return retry_flush(0);
    if (argc == 2 && !strcmp(argv[1], "replace")) return replace_document();
    if (argc == 2 && !strcmp(argv[1], "retry")) return retry_writeback();
    if (argc == 2 && !strcmp(argv[1], "fill")) return fill_disk();
    if (argc == 2 && !strcmp(argv[1], "inodes")) return fill_inodes();
    const char *path = "/mnt/.ext2-writecheck";
    const char *renamed = "/mnt/.ext2-writecheck-renamed";
    unlink(path);
    unlink(renamed);
    rmdir("/mnt/.ext2-writecheck-dir");

    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0640);
    if (fd < 0) { perror("open"); return 1; }
    CHECK(umount("/mnt") == -1 && errno == EBUSY);
    for (off_t off = 0; off < SIZE;) {
        size_t n = (size_t)((SIZE - off) < CHUNK ? SIZE - off : CHUNK);
        fill(off, n);
        if (pwrite(fd, data, n, off) != (ssize_t)n) { perror("pwrite"); return 1; }
        off += n;
    }
    if (fsync(fd) != 0) { perror("fsync"); return 1; }

    for (off_t off = 0; off < SIZE; off += 65537) {
        size_t n = (size_t)((SIZE - off) < CHUNK ? SIZE - off : CHUNK);
        if (n > 65537) n = 65537;
        fill(off, n);
        unsigned char expected[65537];
        memcpy(expected, data, n);
        if (pread(fd, data, n, off) != (ssize_t)n || memcmp(data, expected, n) != 0) {
            fprintf(stderr, "readback mismatch at %ld\n", (long)off);
            return 1;
        }
    }
    CHECK(ftruncate(fd, (off_t)1 << 32) == -1 && errno == EFBIG);
    CHECK(!ftruncate(fd, 12345));
    char *map = mmap(NULL, 12288, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(map != MAP_FAILED && !close(fd));
    CHECK(!munmap(map + 4096, 4096) && !munmap(map, 4096));
    CHECK(umount("/mnt") == -1 && errno == EBUSY);
    CHECK(!munmap(map + 8192, 4096));
    CHECK(!chdir("/mnt") && umount("/mnt") == -1 && errno == EBUSY && !chdir("/"));
    struct stat st;
    fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size != 12345 || close(fd) != 0) return 1;
    if (rename(path, renamed) != 0 || mkdir("/mnt/.ext2-writecheck-dir", 0750) != 0 ||
        rmdir("/mnt/.ext2-writecheck-dir") != 0 || unlink(renamed) != 0) return 1;
    CHECK(!check_links(path, renamed));
    puts("EXT2WRITECHECK_PASS");
    return 0;
}
