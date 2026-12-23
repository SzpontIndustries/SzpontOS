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

static struct statfs available = {.f_type = 0xef53, .f_bsize = 4096};
static int no_space(struct statfs *stats) {
    *stats = available;
    return 0;
}

#define statfs(path, stats) no_space(stats)
#include "userland/szpontinstall/install_boot.h"
#define read test_read
#define write test_write
#include "userland/szpontinstall/install_deploy.c"
#undef write
#undef read

int installer_main(int argc, char **argv);
static uid_t effective_uid;
uid_t test_geteuid(void) { return effective_uid; }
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
    char *verify[] = {"szpontinstall", "--verify-source", NULL};
    assert(installer_main(2, verify) == 1 && !target_opens);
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

static void boot_readers(void) {
    const char *path = "live/szpontinstall/initramfs.tar";
    int next = open("/dev/null", O_RDONLY);
    assert(next >= 0 && !close(next));
    assert(!rename(path, "saved-rescue"));
    assert(!install_boot_load());
    assert(!rename("saved-rescue", path));
    install_boot_t *boot = install_boot_load();
    assert(boot && !rename("live/szpontinstall", "saved-boot"));
    const char *paths[] = {"boot/szpontos-kernel", "EFI/BOOT/BOOTX64.EFI", "boot/initramfs.tar"};
    for (unsigned i = 0; i < INSTALL_BOOT_FILES; i++) {
        esp_file_t file = install_boot_files(boot)[i];
        assert(!strcmp(file.path, paths[i]));
        uint8_t buf[257], expected[257];
        const char *name = strrchr(file.path, '/') + 1;
        char saved[64];
        snprintf(saved, sizeof(saved), "saved-boot/%s", name);
        int fd = open(saved, O_RDONLY);
        assert(fd >= 0 && (uint64_t)lseek(fd, 0, SEEK_END) == file.size);
        for (int pass = 0; pass < 2; pass++) {
            for (uint64_t off = 0; off < file.size; off += sizeof(buf)) {
                size_t n = file.size - off < sizeof(buf) ? file.size - off : sizeof(buf);
                assert(pread(fd, expected, n, off) == (ssize_t)n);
                assert(!file.read_at(file.source, off, buf, n) && !memcmp(buf, expected, n));
            }
        }
        assert(file.read_at(file.source, file.size - 1, buf, 2));
        assert(file.read_at(file.source, UINT64_MAX, buf, 1));
        assert(!close(fd));
    }
    install_boot_release(boot);
    assert(!rename("saved-boot", "live/szpontinstall"));
    assert(open("/dev/null", O_RDONLY) == next && !close(next));
}

static void metadata_tests(install_manifest_t *m) {
    assert(!lookup(m, m->count, FSTAB));
    unsigned i = lookup(m, m->count, "etc/rc") - m->entries;
    strcpy(m->entries[i].path, FSTAB);
    assert(!valid_entry(m, i));
    strcpy(m->entries[i].path, "etc/rc");

    fstab_t table;
    install_root_t root = {.partuuid = "01234567-89ab-4cde-8012-3456789abcde"};
    assert(!make_fstab(&table, NULL) && !make_fstab(&table, &root));
    root.ext2_uuid[15] = 1;
    assert(make_fstab(&table, &root));
    assert(!strcmp(table.text, "PARTUUID=01234567-89ab-4cde-8012-3456789abcde / ext2 rw 0 1\n"));
    assert(!table.entry.uid && !table.entry.gid && table.entry.mode == 0644);
    available.f_bavail = m->blocks + 1;
    available.f_ffree = m->count + 1;
    assert(mounted_pass(m, &root, &table, false) < 0);
    available.f_bavail++;
    available.f_ffree--;
    assert(mounted_pass(m, &root, &table, false) < 0);

    /* The host fixture runs without privileges. */
    table.entry.uid = getuid();
    table.entry.gid = getgid();
    const char *path = "target/" FSTAB;
    assert(!deploy_fstab(&table, path, false) && !deploy_fstab(&table, path, true));
    assert(deploy_fstab(&table, path, false) < 0);
    assert(!chmod(path, 0600) && deploy_fstab(&table, path, true) < 0);
    int fd = open(path, O_WRONLY);
    assert(fd >= 0 && !chmod(path, 0644) && pwrite(fd, "9", 1, 9) == 1 && !close(fd));
    assert(deploy_fstab(&table, path, true) < 0);
    root.partuuid[36] = 'x';
    assert(!make_fstab(&table, &root));
    strcpy(root.partuuid, "00000000-0000-0000-0000-000000000000");
    assert(!make_fstab(&table, &root));
    root.partuuid[0] = 'g';
    assert(!make_fstab(&table, &root));
    root.partuuid[0] = 0;
    assert(!make_fstab(&table, &root));
}

int main(int argc, char **argv) {
    if (argc > 1) {
        int rc = installer_main(argc, argv);
        assert(!target_opens);
        return rc;
    }
    char *install[] = {"szpontinstall", "--install", "--disk", "/dev/sda", "--confirm-erase", "/dev/sda", NULL};
    effective_uid = 1000;
    assert(installer_main(6, install) == 1 && !target_opens);
    effective_uid = 0;
    boot_readers();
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
    assert(!mkdir("target", 0700));
    assert(!populate(m, "live", "target", false));
    assert(!populate(m, "live", "target", true));
    metadata_tests(m);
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
