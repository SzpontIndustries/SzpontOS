#define _DEFAULT_SOURCE 1
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

static int short_write, target_opens;
static ino_t unreadable;

static ssize_t test_read(int fd, void *data, size_t size) {
    struct stat st;
    if (unreadable && !fstat(fd, &st) && st.st_ino == unreadable && lseek(fd, 0, SEEK_CUR) > 0) {
        unreadable = 0;
        errno = EIO;
        return -1;
    }
    return read(fd, data, size);
}

static ssize_t test_write(int fd, const void *data, size_t size) {
    return write(fd, data, short_write ? size - 1 : size);
}

static int no_space(struct statfs *stats) {
    *stats = (struct statfs){.f_type = 0xef53, .f_bsize = 4096, .f_ffree = 1000};
    return 0;
}

#define statfs(path, stats) no_space(stats)
#define LIVE_ROOT "live"
#define read test_read
#define write test_write
#include "userland/bin/install_deploy.c"
#undef write
#undef read

int installer_main(int argc, char **argv);
uid_t test_geteuid(void) { return 0; }
int test_ioctl(int fd, unsigned long request, ...) {
    (void)fd;
    (void)request;
    abort();
}

/* Stop at the first target open. No writable descriptor can reach disk I/O. */
int test_open(const char *path, int flags, ...) {
    if (!strcmp(path, "/dev/sda")) {
        ++target_opens;
        errno = EACCES;
        return -1;
    }
    assert(flags == (O_RDONLY | O_NONBLOCK));
    return open(path, flags);
}

static void deploy_cli(int expected_opens) {
    char *args[] = {"szpontinstall", "--deploy", "--disk", "/dev/sda", "--confirm-erase", "/dev/sda", NULL};
    assert(installer_main(6, args) == 1);
    assert(target_opens == expected_opens);
}

static void source_failures(void) {
    const char *path = "live/bin/sh";
    int fd = open(path, O_RDWR);
    struct stat st;
    assert(fd >= 0 && !fstat(fd, &st));
    off_t last = st.st_size - 1;
    unsigned char original;
    assert(pread(fd, &original, 1, last) == 1);
    unsigned char changed = original ^ 1;
    assert(pwrite(fd, &changed, 1, last) == 1);
    deploy_cli(0);
    assert(!ftruncate(fd, last));
    deploy_cli(0);
    assert(pwrite(fd, &original, 1, last) == 1 && !close(fd));
    unreadable = st.st_ino;
    deploy_cli(0);
    assert(!unreadable);
    assert(!rename(path, "saved-sh"));
    deploy_cli(0);
    assert(!rename("saved-sh", path));
    deploy_cli(1);
}

int main(void) {
    source_failures();
    install_manifest_t *m = install_manifest_load();
    assert(m && !lookup(m, m->count, "tmp/session"));
    entry_t first = m->entries[0];
    strcpy(m->entries[0].path, "..");
    assert(!valid_entry(m, 0));
    m->entries[0] = first;
    m->entries[0].kind = 'l';
    strcpy(m->entries[0].link, "/");
    assert(!valid_entry(m, 1));
    m->entries[0] = first;
    assert(mounted_pass(m, (uint8_t[16]){0}, false) < 0);
    assert(!mkdir("target", 0700));
    assert(!populate(m, "live", "target", false));
    assert(!populate(m, "live", "target", true));
    int fd = open("target/bin/sh", O_WRONLY);
    assert(fd >= 0 && write(fd, "!", 1) == 1 && !close(fd));
    assert(populate(m, "live", "target", true) < 0);
    short_write = 1;
    assert(stream(lookup(m, m->count, "bin/sh"), "live/bin/sh", "partial") < 0);
    assert(!mkdir("unsafe", 0700) && !symlink("../live/bin", "unsafe/bin"));
    assert(populate(m, "live", "unsafe", false) < 0);
    free(m);
    puts("PASS deployment: metadata, streaming, corruption, capacity, short write and path isolation");
    return 0;
}
