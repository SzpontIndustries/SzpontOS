#define _DEFAULT_SOURCE 1
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/szpont_block.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/mount.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdbool.h>

static int short_write, target_opens, interrupt_read;
static ino_t unreadable;
static unsigned mounts, unmounts, syncs, payload_reads;
static ino_t partition, marker_inode, fstab_inode;
static int inspecting, forbid_payload;
static const char *esp_image;
static unsigned inventories;
/* GUI workers fork. Read these counters only after receiving the final frame
 * (which reaps the worker), before starting another one. */
static struct gui_activity { unsigned scans, write_opens, mounts; } *activity;

int test_scandir(const char *path, struct dirent ***entries, int (*filter)(const struct dirent *),
                 int (*compare)(const struct dirent **, const struct dirent **)) {
    assert(!strcmp(path, "block"));
    inventories++;
    if (inventories == 2 && getenv("TEST_WIZARD_CHANGE"))
        assert(!rename("pending", "block/sda/model"));
    if (activity) activity->scans++;
    return scandir(path, entries, filter, compare);
}

static ssize_t test_read(int fd, void *data, size_t size) {
    assert(!forbid_payload);
    if (interrupt_read) {
        interrupt_read = 0;
        errno = EINTR;
        return -1;
    }
    struct stat st;
    if (inspecting && mounts != unmounts) {
        assert(!fstat(fd, &st));
        if (st.st_ino != marker_inode && st.st_ino != fstab_inode) payload_reads++;
    }
    if (unreadable && !fstat(fd, &st) && st.st_ino == unreadable && lseek(fd, 0, SEEK_CUR) > 0) {
        unreadable = 0;
        errno = EIO;
        return -1;
    }
    return read(fd, data, size);
}

static ssize_t test_write(int fd, const void *data, size_t size) {
    assert(!inspecting);
    return write(fd, data, short_write ? size - 1 : size);
}

static struct statfs available = {.f_type = 0xef53, .f_bsize = 4096};
static int no_space(struct statfs *stats) {
    *stats = available;
    return 0;
}

#define TARGET "mountdir"
_Static_assert(sizeof(TARGET "/") == sizeof("/install/"), "production path budget");
#define MARKER TARGET "/etc/szpontinstall.commit"
#define TABLE TARGET "/etc/fstab"
enum fault { NONE, LOW_BLOCKS, LOW_INODES, BAD_SYSTEM, BAD_UUID, SHORT_COMMIT, SYNC_ERROR, BAD_COMMIT, BUSY,
             MOUNT_ERROR, REMOVE_ERROR, WRONG_MODE, WRONG_OWNER, ETC_MODE, ETC_OWNER, ETC_IO,
             NO_COMMIT, COMMIT_IO, NO_TABLE, TABLE_UUID, TABLE_MODE, TABLE_OWNER, TABLE_IO };
static enum fault fault;
static struct test_metadata { uid_t uid; gid_t gid; mode_t mode; } etc_path, fstab_path, fstab_fd;
static int etc_error;

static void mock_metadata(struct stat *st, struct test_metadata metadata) {
    st->st_uid = metadata.uid;
    st->st_gid = metadata.gid;
    if (metadata.mode) st->st_mode = (st->st_mode & ~07777) | metadata.mode;
}

static enum { MARKER_OK, BAD_UID, BAD_GID, FSTAT_ERROR } marker_fault;
static int marker_fd;

static int mock_fstat(int fd, struct stat *st) {
    int rc = fstat(fd, st);
    if (!rc && st->st_ino == partition) st->st_mode = S_IFBLK;
    if (!rc && st->st_ino == fstab_inode) mock_metadata(st, fstab_fd);
    if (!rc && st->st_ino == marker_inode) {
        marker_fd = fd;
        if (marker_fault == FSTAT_ERROR) { errno = EIO; return -1; }
        /* Simulate a metadata change after a successful root:root lstat. */
        st->st_uid = marker_fault == BAD_UID ? 1000 : 0;
        st->st_gid = marker_fault == BAD_GID ? 1000 : 0;
    }
    return rc;
}

static unsigned marker_checks, table_checks;
static bool boot_binary_path(const char *path) {
    const char *relative;
    if (!strncmp(path, TARGET "/", sizeof(TARGET))) relative = path + sizeof(TARGET);
    else if (!strncmp(path, "target/", 7)) relative = path + 7;
    else return false;
    return !strcmp(relative, "bin") || !strcmp(relative, "bin/init") || !strcmp(relative, "lib") ||
           !strncmp(relative, "lib/", 4) || !strcmp(relative, "usr") || !strcmp(relative, "usr/lib") ||
           !strcmp(relative, "usr/lib/runtime.1");
}

static int mock_lstat(const char *path, struct stat *st) {
    if (!strcmp(path, MARKER)) marker_checks++;
    if (!strcmp(path, TARGET "/etc/fstab")) table_checks++;
    if (etc_error && !strcmp(path, TARGET "/etc")) { errno = etc_error; return -1; }
    if (!strcmp(path, TARGET) && getenv("TEST_INSPECT_ERROR")) { errno = EIO; return -1; }
    int rc = lstat(path, st);
    if (!rc && (!strcmp(path, TARGET "/etc") || !strcmp(path, "target/etc"))) mock_metadata(st, etc_path);
    if (!rc && fault == WRONG_OWNER && !strcmp(path, TARGET "/bin/sh")) st->st_uid++;
    if (!rc && (!strcmp(path, MARKER) || boot_binary_path(path))) st->st_uid = st->st_gid = 0;
    if (!rc && (!strcmp(path, TARGET "/etc/fstab") || !strcmp(path, "target/etc/fstab") ||
                !strcmp(path, "test-fstab"))) {
        fstab_inode = st->st_ino;
        mock_metadata(st, fstab_path);
    }
    return rc;
}

static int mock_mkdir(const char *path, mode_t mode) {
    assert(!esp_image || inspecting);
    if (!strcmp(path, TARGET)) {
        assert(mode == 0700);
        if (getenv("TEST_MKDIR_RACE")) assert(!mkdir(path, 0755));
    }
    return mkdir(path, mode);
}

static int mock_chown(const char *path, uid_t uid, gid_t gid) {
    if (boot_binary_path(path) || !strcmp(path, TARGET "/etc") || !strcmp(path, "target/etc") || !strcmp(path, MARKER) ||
        !strcmp(path, TARGET "/etc/fstab") || !strcmp(path, "target/etc/fstab")) {
        assert(!uid && !gid);
        if (!strcmp(path, MARKER)) {
            struct stat st;
            assert(!lstat(path, &st));
            marker_inode = st.st_ino;
        }
        return 0;
    }
    return chown(path, uid, gid);
}

static void corrupt(const char *path, off_t offset) {
    int fd = open(path, O_WRONLY);
    assert(fd >= 0 && pwrite(fd, "!", 1, offset) == 1 && !close(fd));
}

static int mock_mount(const char *device, unsigned flags) {
    if (activity) activity->mounts++;
    if (inspecting) {
        assert(flags == MS_RDONLY && mounts == unmounts && !strcmp(device, esp_image ? "/dev/root" : "/dev/sda2"));
        if (fault == MOUNT_ERROR) { errno = EIO; return -1; }
        assert(!rename("inspected", TARGET));
        available.f_flags = fault == WRONG_MODE ? 0 : flags;
        mounts++;
        return 0;
    }
    assert(mounts == unmounts && flags == (mounts % 2 ? MS_RDONLY : 0));
    assert((access(MARKER, F_OK) == 0) == (mounts == 3));
    available.f_flags = flags;
    mounts++;
    if (mounts == 2 && fault == BAD_SYSTEM) corrupt(TARGET "/bin/sh", 0);
    if (mounts == 3 && fault == SHORT_COMMIT) short_write = 1;
    if (mounts == 4) {
        marker_checks = table_checks = 0;
        switch (fault) {
        case ETC_MODE: etc_path.mode = 0775; break;
        case ETC_OWNER: etc_path.uid = 1000; break;
        case ETC_IO: etc_error = EIO; break;
        case NO_COMMIT: assert(!unlink(MARKER)); break;
        case BAD_COMMIT: corrupt(MARKER, 0); break;
        case COMMIT_IO: marker_fault = FSTAT_ERROR; break;
        case NO_TABLE: assert(!unlink(TABLE)); break;
        case TABLE_UUID: {
            int fd = open(TABLE, O_WRONLY);
            assert(fd >= 0 && pwrite(fd, "1", 1, strlen("PARTUUID=")) == 1 && !close(fd));
            break;
        }
        case TABLE_MODE: fstab_path.mode = 0666; break;
        case TABLE_OWNER: fstab_fd.gid = 1000; break;
        case TABLE_IO: unreadable = fstab_inode; break;
        default: assert(fault == NONE);
        }
    }
    return 0;
}

static int mock_umount(void) {
    assert(++unmounts == mounts);
    if (fault == BUSY) { errno = EBUSY; return -1; }
    if (inspecting) assert(!rename(TARGET, "inspected") && !mkdir(TARGET, 0700));
    if (fault == REMOVE_ERROR) assert(!mkdir(TARGET "/busy", 0700));
    if (unmounts == 2 && fault == BAD_UUID) corrupt("partition", 1024 + 119);
    return 0;
}

static int mock_sync(int fd) {
    assert(fd >= 0 && !(available.f_flags & MS_RDONLY));
    if (++syncs == 2 && fault == SYNC_ERROR) { errno = EIO; return -1; }
    return 0;
}

#define statfs(path, stats) no_space(stats)
#define fstat mock_fstat
#define lstat mock_lstat
#define chown mock_chown
#define mount(dev, path, type, flags, data) mock_mount(dev, flags)
#define umount(path) mock_umount()
#define fsync mock_sync
#define mkdir mock_mkdir
#include "userland/lib/libszpontinstall/install_boot.h"
#define read test_read
#define write test_write
#include "userland/lib/libszpontinstall/install_deploy.c"
#undef write
#undef read
#undef fstat
#undef lstat
#undef chown
#undef mount
#undef umount
#undef fsync
#undef mkdir
#include "userland/lib/libszpontinstall/install_preview.h"
#include "userland/szpontinstall/install_gui_controller.h"

int installer_main(int argc, char **argv);
static uid_t effective_uid;
uid_t test_geteuid(void) { return effective_uid; }
static const char *late_node;
static int image_fd = -1, reserved, generated, prepared;

int test_entropy(void *buf, size_t size) {
    if (!late_node || size != 48) return getentropy(buf, size);
    assert(!generated);
    generated = 1;
    /* Three distinct GPT GUIDs; root is abababab-abab-4bab-abab-abababababab. */
    memset(buf, 0xab, size);
    ((unsigned char *)buf)[0] = 1;
    ((unsigned char *)buf)[16] = 2;
    return 0;
}

void test_ext2_uuid(const ext2_context_t *ctx, uint8_t out[16]) {
    install_ext2_uuid(ctx, out);
    if (!late_node) return;
    /* Last step of prepare_in_memory(), after both earlier inventory reads. */
    assert(generated && !prepared && reserved == target_opens);
    if (reserved) assert(fcntl(image_fd, F_GETFD) >= 0 && !access(TARGET, F_OK));
    if (getenv("TEST_LATE_REMOVE")) assert(!unlink(late_node));
    else assert(!rename("pending", late_node));
    prepared = 1;
}

int test_ioctl(int fd, unsigned long request, ...) {
    assert(late_node && fd == image_fd && request == SZPONT_BLK_RESERVE && !reserved);
    assert(!flock(fd, LOCK_EX | LOCK_NB));
    reserved = 1;
    return 0;
}

int test_open(const char *path, int flags, ...) {
    if (!strcmp(path, "/dev/sda") || (activity && !strcmp(path, "/dev/sdc"))) {
        ++target_opens;
        if (activity) {
            if ((flags & O_ACCMODE) != O_RDONLY) activity->write_opens++;
            return open("target.img", flags);
        }
        if (late_node) {
            assert(flags == O_RDWR && target_opens == 1);
            image_fd = open("target.img", flags);
            assert(image_fd >= 0);
            return image_fd;
        }
        if (esp_image) {
            assert(flags == O_RDONLY);
            return open(esp_image, flags);
        }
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
    assert(lstat(TARGET, &st) && errno == ENOENT);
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

static void capacity_tests(void) {
    install_manifest_t *m = calloc(1, sizeof(*m) + sizeof(entry_t));
    assert(m);
    m->count = 1;
    m->entries[0].kind = 'f';
    const struct { uint32_t size; uint64_t blocks; } cases[] = {
        {0, 1}, {1, 2}, {12 * 4096, 13}, {12 * 4096 + 1, 15},
        {(12 + 1024) * 4096, 1 + 12 + 1024 + 1},
        {(12 + 1024) * 4096 + 1, 1 + 12 + 1024 + 1 + 3},
        {UINT32_MAX, 1 + 1048576 + 2 + 1023}
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        m->entries[0].size = cases[i].size;
        install_requirements_t deploy, install;
        assert(install_requirements(m, false, &deploy));
        assert(deploy.blocks == cases[i].blocks + 2 && deploy.inodes == 2);
        assert(install_requirements(m, true, &install));
        assert(install.blocks == deploy.blocks + 2 && install.inodes == deploy.inodes + 1);
        assert(install_capacity_ok(install, install.blocks, install.inodes));
        assert(!install_capacity_ok(install, install.blocks - 1, install.inodes));
        assert(!install_capacity_ok(install, install.blocks, install.inodes - 1));
    }
    install_requirements_t need;
    m->entries[0] = (entry_t){.kind = 'd'};
    assert(install_requirements(m, false, &need) && need.blocks == 4);
    m->entries[0].kind = 'l';
    memset(m->entries[0].link, 'x', 59);
    assert(install_requirements(m, false, &need) && need.blocks == 3);
    m->entries[0].link[59] = 'x';
    assert(install_requirements(m, false, &need) && need.blocks == 4);
    free(m);
}

static void fstab_tests(const fstab_t *table) {
    const char *path = "test-fstab", *uuid = table->partuuid;
    assert(check_install_fstab(path, uuid) == IDENTITY_MISSING);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    struct stat st;
    assert(fd >= 0 && !fstat(fd, &st));
    assert(dprintf(fd, "  # %s\n/dev/data /home ext2 defaults 0 2\n", table->text) > 0);
    assert(!valid_install_fstab(path, uuid));
    assert(dprintf(fd, "\tPARTUUID=%s\t/  ext2 ro 0 1 # system\nproc /proc proc defaults\n", uuid) > 0);
    interrupt_read = 1;
    assert(valid_install_fstab(path, uuid) && !interrupt_read);
    const struct test_metadata invalid[] = {
        {.uid = 1000}, {.gid = 1000}, {.mode = 0664}, {.mode = 0646}, {.mode = 0666},
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
        /* Reject either observation even when the other one is safe. */
        fstab_path = invalid[i];
        assert(check_install_fstab(path, uuid) == IDENTITY_INVALID);
        fstab_path = (struct test_metadata){0};
        fstab_fd = invalid[i];
        assert(check_install_fstab(path, uuid) == IDENTITY_INVALID);
        fstab_fd = (struct test_metadata){0};
    }
    assert(!fchmod(fd, 0644) && valid_install_fstab(path, uuid));
    unreadable = st.st_ino;
    assert(check_install_fstab(path, uuid) == IDENTITY_IO && !unreadable);
    assert(!symlink(path, "linked-fstab") && !valid_install_fstab("linked-fstab", uuid));
    assert(dprintf(fd, "%s", table->text) > 0 && !valid_install_fstab(path, uuid));

    assert(!ftruncate(fd, 0) && !lseek(fd, 0, SEEK_SET));
    assert(dprintf(fd, "PARTUUID=%s / ext4 rw 0 1\n", uuid) > 0 && !valid_install_fstab(path, uuid));
    assert(!ftruncate(fd, 0) && !lseek(fd, 0, SEEK_SET));
    assert(dprintf(fd, "%s", table->text) > 0);
    assert(!valid_install_fstab(path, "11234567-89ab-4cde-8012-3456789abcde"));
    assert(!ftruncate(fd, table->entry.size - 1) && !valid_install_fstab(path, uuid));

    char data[INSTALL_FSTAB_LIMIT + 1];
    memset(data, 'x', sizeof(data));
    memcpy(data, table->text, table->entry.size);
    data[table->entry.size] = '#';
    data[INSTALL_FSTAB_LIMIT - 1] = '\n';
    assert(pwrite(fd, data, INSTALL_FSTAB_LIMIT, 0) == INSTALL_FSTAB_LIMIT && valid_install_fstab(path, uuid));
    assert(pwrite(fd, "\0", 1, INSTALL_FSTAB_LIMIT - 2) == 1 && !valid_install_fstab(path, uuid));
    assert(pwrite(fd, "xx\n", 3, INSTALL_FSTAB_LIMIT - 2) == 3 && !valid_install_fstab(path, uuid));
    assert(!close(fd));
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

    const char *path = "target/" FSTAB;
    assert(!deploy_fstab(&table, path, false) && !deploy_fstab(&table, path, true));
    assert(valid_install_fstab(path, root.partuuid));
    fstab_tests(&table);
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

static void commit_metadata_tests(const install_root_t *root) {
    for (marker_fault = BAD_UID; marker_fault <= FSTAT_ERROR; marker_fault++) {
        marker_fd = -1;
        assert(!valid_install_commit(MARKER, root->partuuid));
        assert(marker_fd >= 0 && fcntl(marker_fd, F_GETFD) == -1 && errno == EBADF);
        assert(commit_pass(root, true) < 0);
    }
    marker_fault = MARKER_OK;
    const mode_t modes[] = {0600, 0664, 0777, 04644, 02644, 01644};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(*modes); i++) {
        assert(!chmod(MARKER, modes[i]));
        assert(!valid_install_commit(MARKER, root->partuuid));
        assert(commit_pass(root, true) < 0);
    }
    assert(!chmod(MARKER, 0644) && valid_install_commit(MARKER, root->partuuid));
    assert(!rename(MARKER, MARKER ".saved") && !symlink("szpontinstall.commit.saved", MARKER));
    assert(!valid_install_commit(MARKER, root->partuuid));
    assert(!rename(MARKER ".saved", MARKER));
}

static void check_progress(void *context, enum deploy_phase phase, uint64_t bytes, unsigned done, unsigned total) {
    unsigned *started = context;
    if (phase == SYNC_SYSTEM || phase == SYNC_COMMIT) {
        assert(!bytes && !done && !total && mounts == unmounts + 1);
        assert(*started == (phase == SYNC_SYSTEM ? 1U : 3U));
        return;
    }
    if (!done) {
        assert((unsigned)phase == *started && mounts == *started && mounts == unmounts);
        assert(bytes && total);
        ++*started;
    } else {
        assert(phase <= VERIFY_SYSTEM && *started == (unsigned)phase + 1);
        assert(done <= total && mounts == unmounts + 1);
    }
}

static void commit_tests(install_manifest_t *m) {
    install_root_t root = {.partuuid = "01234567-89ab-4cde-8012-3456789abcde"};
    root.ext2_uuid[15] = 1;
    const struct { bool commit; enum fault fault; unsigned passes, syncs; } cases[] = {
        {false, LOW_BLOCKS, 1, 0}, {true, LOW_INODES, 1, 0}, {false, BUSY, 1, 1},
        {false, NONE, 2, 1}, {true, BAD_SYSTEM, 2, 1}, {true, BAD_UUID, 2, 1},
        {true, SHORT_COMMIT, 3, 1}, {true, SYNC_ERROR, 3, 2},
        {true, ETC_MODE, 4, 2}, {true, ETC_OWNER, 4, 2}, {true, ETC_IO, 4, 2},
        {true, NO_COMMIT, 4, 2}, {true, BAD_COMMIT, 4, 2}, {true, COMMIT_IO, 4, 2},
        {true, NO_TABLE, 4, 2}, {true, TABLE_UUID, 4, 2}, {true, TABLE_MODE, 4, 2},
        {true, TABLE_OWNER, 4, 2}, {true, TABLE_IO, 4, 2}, {true, NONE, 4, 2}
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        fault = cases[i].fault;
        install_requirements_t need;
        assert(install_requirements(m, cases[i].commit, &need));
        assert(install_capacity_ok(need, need.blocks, need.inodes));
        available.f_bavail = need.blocks - (fault == LOW_BLOCKS);
        available.f_ffree = need.inodes - (fault == LOW_INODES);
        mounts = unmounts = syncs = short_write = 0;
        etc_path = fstab_path = fstab_fd = (struct test_metadata){0};
        etc_error = 0;
        marker_fault = MARKER_OK;
        int fd = open("partition", O_CREAT | O_TRUNC | O_WRONLY, 0600);
        struct stat st;
        assert(fd >= 0 && !fstat(fd, &st));
        partition = st.st_ino;
        assert(pwrite(fd, "\x53\xef", 2, 1024 + 56) == 2);
        assert(pwrite(fd, root.ext2_uuid, 16, 1024 + 104) == 16 && !close(fd));
        install_target_t target = TARGET_UNOWNED;
        assert(!install_target_check() && !install_target_create(&target));
        unsigned started = 0;
        int rc = install_deploy(m, "partition", &root, cases[i].commit, &target, check_progress, &started);
        if (!rc && fault != NONE) fprintf(stderr, "Unexpected success: fault %d on mount %u\n", fault, mounts);
        assert((rc == 0) == (fault == NONE));
        assert(started == mounts + (fault == BAD_UUID));
        assert(target == (fault == BUSY ? TARGET_MOUNTED : TARGET_PRIVATE));
        assert(mounts == cases[i].passes && unmounts == mounts && syncs == cases[i].syncs);
        if (mounts == 1 && fault != BUSY) assert(access(TARGET "/bin", F_OK) && errno == ENOENT);
        if (mounts == 2) assert(access(MARKER, F_OK) && errno == ENOENT);
        if (mounts == 4) {
            bool etc_ok = fault != ETC_MODE && fault != ETC_OWNER && fault != ETC_IO;
            bool commit_ok = etc_ok && fault != NO_COMMIT && fault != BAD_COMMIT && fault != COMMIT_IO;
            assert(marker_checks == (unsigned)etc_ok && table_checks == (unsigned)commit_ok && !unreadable);
        }
        if (mounts == 4 && fault == NONE) {
            assert(valid_install_commit(MARKER, root.partuuid));
            commit_metadata_tests(&root);
            assert(!valid_install_commit(MARKER, "11234567-89ab-4cde-8012-3456789abcde"));
            assert(!truncate(MARKER, INSTALL_COMMIT_SIZE + 1) && !valid_install_commit(MARKER, root.partuuid));
            assert(!truncate(MARKER, INSTALL_COMMIT_SIZE - 1) && !valid_install_commit(MARKER, root.partuuid));
            assert(!unlink(MARKER) && !valid_install_commit(MARKER, root.partuuid));
        }
        char saved[32];
        snprintf(saved, sizeof(saved), "pass-%u", i);
        /* Move the simulated filesystem aside to expose an empty mountpoint. */
        if (fault != BUSY) assert(!rename(TARGET, saved) && !mkdir(TARGET, 0700));
        assert(!install_target_release(&target));
        if (fault == BUSY) assert(!rename(TARGET, saved));
        else assert(lstat(TARGET, &st) && errno == ENOENT);
    }
}

static void root_result(const install_result_t *r, install_check_t status) {
    assert(r->esp.check.status == CHECK_NOT_RUN && !r->esp.mismatch);
    assert(r->root.check.status == status);
    assert(r->root.inspection == r->inspection && r->root.fstab == r->fstab);
    assert((r->root.files == FILES_IO ? FILES_FAILED : r->root.files) == r->files);
    if (status == CHECK_NOT_RUN || r->error == INSTALL_CLEANUP)
        assert(r->root.commit == IDENTITY_UNCHECKED && r->root.files == FILES_UNCHECKED &&
               r->root.inspection == INSPECT_UNKNOWN && r->root.fstab == FSTAB_UNCHECKED);
    if (status == CHECK_NOT_RUN) return;
    assert(r->root.check.error == (status == CHECK_MISMATCH ? INSTALL_VERIFICATION : r->error));
    if (r->error == INSTALL_CLEANUP) assert(r->stage == STAGE_CLEANUP && r->root.check.stage == STAGE_CLEANUP);
    if (r->inspection == INSPECT_NO_COMMIT) assert(r->root.commit == IDENTITY_MISSING);
    if (r->inspection == INSPECT_COMMITTED) assert(r->root.commit == IDENTITY_VALID);
    if (r->files == FILES_FAILED) assert(r->root.check.stage == STAGE_VERIFY);
    if (r->inspection == INSPECT_NO_COMMIT) assert(r->root.check.stage == STAGE_INSPECT);
}

static install_fstab_t inspect_case(install_inspection_t expected, install_error_t error) {
    install_request_t request = {.mode = INSTALL_INSPECT, .disk = "/dev/sda"};
    unsigned before = mounts;
    install_result_t r = install_run(&request, NULL, NULL);
    assert(r.state == DISK_UNCHANGED && r.publication == PUBLICATION_NONE && !target_opens && !syncs);
    assert(r.inspection == expected && r.error == error);
    root_result(&r, error == INSTALL_TARGET ? CHECK_NOT_RUN : error ? CHECK_ERROR :
                    expected == INSPECT_COMMITTED ? CHECK_MATCH : CHECK_MISMATCH);
    if (expected == INSPECT_UNKNOWN || expected == INSPECT_INVALID_ETC) assert(r.fstab == FSTAB_UNCHECKED);
    assert(mounts == before + (error != INSTALL_TARGET && fault != MOUNT_ERROR) && mounts == unmounts);
    assert((access(TARGET, F_OK) == 0) == (error == INSTALL_TARGET || fault == BUSY));
    return r.fstab;
}

static install_fstab_t verify_case(install_inspection_t metadata, install_files_t files, install_error_t error) {
    install_request_t request = {.mode = INSTALL_VERIFY, .disk = "/dev/sda"};
    unsigned before = mounts;
    install_result_t r = install_run(&request, NULL, NULL);
    assert(r.error == error && r.inspection == metadata && r.root.files == files);
    root_result(&r, !error ? CHECK_MATCH : files == FILES_IO || error != INSTALL_VERIFICATION
                    ? CHECK_ERROR : CHECK_MISMATCH);
    if (metadata == INSPECT_UNKNOWN || metadata == INSPECT_INVALID_ETC) assert(r.fstab == FSTAB_UNCHECKED);
    assert(r.state == DISK_UNCHANGED && r.publication == PUBLICATION_NONE && !target_opens && !syncs);
    assert(mounts == before + 1 && mounts == unmounts);
    assert((access(TARGET, F_OK) == 0) == (fault == BUSY || fault == REMOVE_ERROR));
    return r.fstab;
}

static void etc_case(const char *uuid, identity_status_t expected) {
    const identity_mode_t modes[] = {IDENTITY_BOOT, IDENTITY_INSPECT};
    int valid = expected == IDENTITY_VALID;
    assert(!rename("inspected", TARGET));
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        marker_checks = table_checks = 0;
        install_identity_t id = check_install_identity(TARGET, uuid, modes[i]);
        assert(id.etc == expected);
        assert(id.commit == (valid ? IDENTITY_VALID : IDENTITY_UNCHECKED) && id.fstab == id.commit);
        assert(marker_checks == (unsigned)valid && table_checks == (unsigned)valid);
    }
    assert(!rename(TARGET, "inspected"));
    if (valid) {
        inspect_case(INSPECT_COMMITTED, INSTALL_OK);
    } else {
        int io = expected == IDENTITY_IO;
        install_inspection_t diagnosis = io ? INSPECT_UNKNOWN : INSPECT_INVALID_ETC;
        inspect_case(diagnosis, io ? INSTALL_ROOT : INSTALL_OK);
        verify_case(diagnosis, FILES_UNCHECKED, io ? INSTALL_ROOT : INSTALL_VERIFICATION);
        assert(!marker_checks && !table_checks);
    }
}

static void identity_matrix(void) {
    const char *marker = "inspected/" INSTALL_COMMIT_PATH, *table = "inspected/" INSTALL_FSTAB_PATH;
    const char *uuid = "00000000-0000-0000-0000-000000000002";
    const struct test_metadata invalid[] = {
        {.uid = 1000, .mode = 0755}, {.gid = 1000, .mode = 0755}, {.mode = 0775}, {.mode = 0757},
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        etc_path = invalid[i];
        etc_case(uuid, IDENTITY_INVALID);
    }
    etc_path = (struct test_metadata){.mode = 0700};
    etc_case(uuid, IDENTITY_VALID);
    etc_path.mode = 0755;
    etc_case(uuid, IDENTITY_VALID);
    etc_error = EIO;
    etc_case(uuid, IDENTITY_IO);
    etc_error = 0;
    assert(!rename("inspected/etc", "inspected/real-etc"));
    etc_case(uuid, IDENTITY_MISSING);
    assert(!symlink("real-etc", "inspected/etc"));
    etc_case(uuid, IDENTITY_INVALID);
    assert(!unlink("inspected/etc") && !rename("inspected/real-etc", "inspected/etc"));

    static const struct {
        identity_status_t commit, fstab;
        install_inspection_t diagnosis;
    } cases[] = {
        {IDENTITY_VALID,   IDENTITY_VALID,   INSPECT_COMMITTED},
        {IDENTITY_VALID,   IDENTITY_MISSING, INSPECT_INVALID_FSTAB},
        {IDENTITY_VALID,   IDENTITY_INVALID, INSPECT_INVALID_FSTAB},
        {IDENTITY_MISSING, IDENTITY_VALID,   INSPECT_NO_COMMIT},
        {IDENTITY_MISSING, IDENTITY_MISSING, INSPECT_INVALID_FSTAB},
        {IDENTITY_MISSING, IDENTITY_INVALID, INSPECT_INVALID_FSTAB},
        {IDENTITY_INVALID, IDENTITY_VALID,   INSPECT_INVALID_COMMIT},
        {IDENTITY_INVALID, IDENTITY_MISSING, INSPECT_INVALID_COMMIT},
        {IDENTITY_INVALID, IDENTITY_INVALID, INSPECT_INVALID_COMMIT},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        identity_status_t commit = cases[i].commit, fstab = cases[i].fstab;
        if (commit == IDENTITY_MISSING) assert(!rename(marker, "saved-marker"));
        if (fstab == IDENTITY_MISSING) assert(!rename(table, "saved-table"));
        marker_fault = commit == IDENTITY_INVALID ? BAD_UID : MARKER_OK;
        fstab_path.mode = fstab == IDENTITY_INVALID ? 0664 : 0;

        assert(!rename("inspected", TARGET));
        marker_checks = table_checks = 0;
        install_identity_t boot = check_install_identity(TARGET, uuid, IDENTITY_BOOT);
        assert(boot.etc == IDENTITY_VALID && boot.commit == commit);
        assert(boot.fstab == (commit == IDENTITY_VALID ? fstab : IDENTITY_UNCHECKED));
        assert(marker_checks == 1 && table_checks == (commit == IDENTITY_VALID));
        assert(!rename(TARGET, "inspected"));

        install_fstab_t expected = fstab == IDENTITY_VALID ? FSTAB_VALID :
                                   fstab == IDENTITY_MISSING ? FSTAB_MISSING : FSTAB_INVALID;
        marker_checks = table_checks = payload_reads = 0;
        assert(inspect_case(cases[i].diagnosis, INSTALL_OK) == expected);
        assert(marker_checks == 1 && table_checks == 1 && !payload_reads);
        assert(verify_case(cases[i].diagnosis, fstab == IDENTITY_VALID ? FILES_MATCH : FILES_UNCHECKED,
                           cases[i].diagnosis == INSPECT_COMMITTED ? INSTALL_OK : INSTALL_VERIFICATION) == expected);
        assert(marker_checks == 2 && table_checks == 2 && !!payload_reads == (fstab == IDENTITY_VALID));
        if (commit == IDENTITY_MISSING) assert(!rename("saved-marker", marker));
        if (fstab == IDENTITY_MISSING) assert(!rename("saved-table", table));
    }
    fstab_path.mode = 0;
    /* A failed table read overrides even a known malformed marker. */
    marker_fault = BAD_UID;
    unreadable = fstab_inode;
    verify_case(INSPECT_UNKNOWN, FILES_UNCHECKED, INSTALL_ROOT);
    assert(!unreadable);
    marker_fault = FSTAT_ERROR;
    assert(!rename(table, "saved-table"));
    verify_case(INSPECT_UNKNOWN, FILES_UNCHECKED, INSTALL_ROOT);
    assert(!rename("saved-table", table));
    marker_fault = MARKER_OK;
}

static void verification_tests(void) {
    inspecting = 1;
    etc_path.mode = 0755;
    const char *shell = "inspected/bin/sh", *link = "inspected/lib/libpthread.so";
    const char *marker = "inspected/" INSTALL_COMMIT_PATH;
    struct stat st;
    assert(!lstat(marker, &st));
    marker_inode = st.st_ino;
    char *args[] = {"szpontinstall", "--verify", "--disk", "/dev/sda", NULL};
    assert(!installer_main(4, args));
    verify_case(INSPECT_COMMITTED, FILES_MATCH, INSTALL_OK);
    fault = WRONG_MODE;
    verify_case(INSPECT_UNKNOWN, FILES_UNCHECKED, INSTALL_ROOT);
    fault = WRONG_OWNER;
    verify_case(INSPECT_COMMITTED, FILES_FAILED, INSTALL_VERIFICATION);
    fault = NONE;
    assert(!lstat(shell, &st));
    unreadable = st.st_ino;
    verify_case(INSPECT_COMMITTED, FILES_IO, INSTALL_VERIFICATION);
    assert(!unreadable);
    assert(!rename(shell, "saved-sh"));
    verify_case(INSPECT_COMMITTED, FILES_FAILED, INSTALL_VERIFICATION);
    assert(!mkdir(shell, 0751));
    verify_case(INSPECT_COMMITTED, FILES_FAILED, INSTALL_VERIFICATION);
    assert(!rmdir(shell) && !rename("saved-sh", shell) && !chmod(shell, 0644));
    verify_case(INSPECT_COMMITTED, FILES_FAILED, INSTALL_VERIFICATION);
    assert(!chmod(shell, 0751));
    corrupt(shell, 0);
    assert(installer_main(4, args) == 1);
    verify_case(INSPECT_COMMITTED, FILES_FAILED, INSTALL_VERIFICATION);
    int fd = open(shell, O_WRONLY);
    assert(fd >= 0 && write(fd, "\0", 1) == 1 && !close(fd));
    assert(!unlink(link) && !symlink("libm.so", link));
    verify_case(INSPECT_COMMITTED, FILES_FAILED, INSTALL_VERIFICATION);
    assert(!unlink(link) && !symlink("libc.so", link));
    identity_matrix();
    assert(!rename(marker, "saved-marker"));
    verify_case(INSPECT_NO_COMMIT, FILES_MATCH, INSTALL_VERIFICATION);
    assert(installer_main(4, args) == 1);
    assert(lstat(marker, &st) && errno == ENOENT && !rename("saved-marker", marker));
    verify_case(INSPECT_COMMITTED, FILES_MATCH, INSTALL_OK);
    fault = REMOVE_ERROR;
    verify_case(INSPECT_UNKNOWN, FILES_UNCHECKED, INSTALL_CLEANUP);
    assert(!rmdir(TARGET "/busy") && !rmdir(TARGET));
    fault = BUSY;
    verify_case(INSPECT_UNKNOWN, FILES_UNCHECKED, INSTALL_CLEANUP);
    assert(!rename(TARGET, "inspected"));
}

static void inspection_tests(void) {
    inspecting = 1;
    etc_path.mode = 0755;
    struct stat st;
    assert(!lstat("inspected/" INSTALL_COMMIT_PATH, &st));
    marker_inode = st.st_ino;
    char *args[] = {"szpontinstall", "--inspect", "--disk", "/dev/sda", NULL};
    assert(!installer_main(4, args));
    inspect_case(INSPECT_COMMITTED, INSTALL_OK);
    assert(!chmod("inspected/etc/fstab", 0664));
    inspect_case(INSPECT_INVALID_FSTAB, INSTALL_OK);
    assert(!chmod("inspected/etc/fstab", 0600));
    inspect_case(INSPECT_COMMITTED, INSTALL_OK);
    assert(!mkdir(TARGET, 0700));
    inspect_case(INSPECT_UNKNOWN, INSTALL_TARGET);
    assert(!rmdir(TARGET));
    fault = MOUNT_ERROR;
    inspect_case(INSPECT_UNKNOWN, INSTALL_ROOT);
    fault = WRONG_MODE;
    inspect_case(INSPECT_UNKNOWN, INSTALL_ROOT);
    fault = NONE;
    unreadable = marker_inode;
    inspect_case(INSPECT_UNKNOWN, INSTALL_ROOT);
    assert(!unreadable);
    marker_fault = BAD_UID;
    inspect_case(INSPECT_INVALID_COMMIT, INSTALL_OK);
    marker_fault = MARKER_OK;
    assert(!unlink("inspected/" INSTALL_COMMIT_PATH));
    inspect_case(INSPECT_NO_COMMIT, INSTALL_OK);
    assert(!lstat("inspected/etc/fstab", &st));
    unreadable = st.st_ino;
    inspect_case(INSPECT_UNKNOWN, INSTALL_ROOT);
    corrupt("inspected/etc/fstab", 0);
    inspect_case(INSPECT_INVALID_FSTAB, INSTALL_OK);
    assert(!rename("inspected/etc", "inspected/redirect") && !symlink("redirect", "inspected/etc"));
    marker_checks = table_checks = 0;
    inspect_case(INSPECT_INVALID_ETC, INSTALL_OK);
    assert(!marker_checks && !table_checks);
    fault = BUSY;
    inspect_case(INSPECT_UNKNOWN, INSTALL_CLEANUP);
    assert(!rename(TARGET, "inspected"));
    assert(installer_main(4, args) == 1);
    assert(!rename(TARGET, "inspected"));
}

static unsigned open_descriptors(void) {
    DIR *dir = opendir("/proc/self/fd");
    assert(dir);
    unsigned count = 0;
    while (readdir(dir)) count++;
    assert(!closedir(dir));
    return count;
}

static int verify_all(int argc, char **argv) {
    const char *esp = getenv("TEST_ESP_RESULT"), *root = getenv("TEST_ROOT_RESULT");
    inspecting = 1;
    forbid_payload = !strcmp(root, "skip");
    if (!strcmp(root, "cleanup")) fault = BUSY;
    if (!strcmp(root, "error")) fault = WRONG_MODE;
    struct stat st;
    if (!lstat("inspected/" INSTALL_COMMIT_PATH, &st)) marker_inode = st.st_ino;
    else assert(!strcmp(root, "missing-marker") && errno == ENOENT);
    unsigned before = open_descriptors();
    install_request_t request = {.mode = INSTALL_VERIFY_ALL, .disk = argv[3]};
    install_result_t r = install_run(&request, NULL, NULL);
    assert(inventories == 1 && r.state == DISK_UNCHANGED && !syncs);
    if (forbid_payload) {
        root_result(&r, CHECK_NOT_RUN);
        assert(r.error == INSTALL_UNSAFE && !mounts && !target_opens);
    } else {
        assert(mounts == 1 && unmounts == 1 && target_opens == 1);
        assert(r.esp.check.stage == STAGE_VERIFY_ESP);
        if (!strcmp(esp, "match")) assert(r.esp.check.status == CHECK_MATCH && !r.esp.check.error);
        else if (!strcmp(esp, "error"))
            assert(r.esp.check.status == CHECK_ERROR && r.esp.check.error == INSTALL_OPEN);
        else assert(r.esp.check.status == CHECK_MISMATCH && r.esp.cause == ESP_MISMATCH &&
                    r.esp.mismatch && !strcmp(r.esp.mismatch, esp));
        if (fault == BUSY) {
            assert(r.error == INSTALL_CLEANUP && r.stage == STAGE_CLEANUP &&
                   r.root.check.status == CHECK_ERROR && r.root.check.error == INSTALL_CLEANUP &&
                   r.root.check.stage == STAGE_CLEANUP && r.root.commit == IDENTITY_UNCHECKED &&
                   r.root.files == FILES_UNCHECKED && r.root.inspection == INSPECT_UNKNOWN &&
                   r.root.fstab == FSTAB_UNCHECKED);
            assert(!rename(TARGET, "inspected"));
        } else if (fault == WRONG_MODE) {
            assert(r.root.check.status == CHECK_ERROR && r.error == INSTALL_ROOT &&
                   r.stage == STAGE_INSPECT && r.detail == r.root.check.detail && r.detail);
        } else if (!strcmp(root, "missing-marker") || !strcmp(root, "invalid-marker")) {
            assert(r.root.check.status == CHECK_MISMATCH && r.root.check.stage == STAGE_INSPECT);
            assert(r.root.inspection == (!strcmp(root, "missing-marker") ? INSPECT_NO_COMMIT : INSPECT_INVALID_COMMIT));
            assert(r.root.files == FILES_MATCH && r.root.fstab == FSTAB_VALID);
        } else {
            bool match = !strcmp(root, "match");
            assert(r.root.check.status == (match ? CHECK_MATCH : CHECK_MISMATCH));
            assert(r.root.check.stage == STAGE_VERIFY && r.root.commit == IDENTITY_VALID &&
                   r.root.fstab == FSTAB_VALID && r.root.files == (match ? FILES_MATCH : FILES_FAILED));
            assert(r.error == (r.esp.check.error ? r.esp.check.error : match ? INSTALL_OK : INSTALL_VERIFICATION));
            assert(r.stage == (r.esp.check.error ? STAGE_VERIFY_ESP : STAGE_VERIFY));
        }
    }
    int rc = installer_main(argc, argv);
    if (fault == BUSY) assert(!rename(TARGET, "inspected"));
    assert(inventories == 2 && !syncs && open_descriptors() == before);
    assert(mounts == (forbid_payload ? 0 : 2) && unmounts == mounts && target_opens == (int)mounts);
    return rc;
}

static install_gui_update_t gui_result(install_gui_controller_t *controller, unsigned scans) {
    install_gui_update_t update;
    assert(controller && install_gui_fd(controller) >= 0);
    while (!install_gui_receive(controller, &update) || !update.final) {}
    assert(install_gui_fd(controller) == -1 && activity->scans > scans);
    assert(!activity->write_opens && !activity->mounts);
    assert(!strcmp(update.outcome, "Disk unchanged. Cleanup: OK."));
    return update;
}

static install_gui_controller_t *gui_preflight(install_view_t *view) {
    view->selected = install_disk_at(view, 0);
    assert(view->selected && !strcmp(view->selected->name, "sda"));
    unsigned scans = activity->scans;
    install_gui_controller_t *controller = install_gui_preflight(view, PROFILE_CLI, -1, NULL);
    install_gui_update_t update = gui_result(controller, scans);
    assert(update.success && strstr(update.message, "Preflight passed"));
    return controller;
}

static void gui_refusal(install_refusal_t expected) {
    activity = mmap(NULL, sizeof(*activity), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(activity != MAP_FAILED);
    install_view_t view = {0};
    install_refresh(&view, NULL);
    view.selected = install_disk_at(&view, 1);
    assert(view.selected && !strcmp(view.selected->name, "sdc"));
    unsigned scans = activity->scans;
    install_gui_controller_t *controller = install_gui_preflight(&view, PROFILE_CLI, -1, NULL);
    view.selected = install_disk_at(&view, 0);
    install_gui_update_t u = gui_result(controller, scans);
    assert(!u.success && !u.safe_to_reselect && !u.preview.stale && u.preview.refusal == expected);
    assert(!u.preview.layout[0] && !u.preview.ranges[0] && u.preview.advice[0]);
    assert(strstr(u.preview.status, "/dev/sdc:") && !strstr(u.preview.status, "/dev/sda"));
    if (expected == REFUSAL_PARTITIONS)
        assert(!strcmp(u.preview.command, "szpontinstall --inspect --disk /dev/sdc"));
    else assert(!strstr(u.preview.command, "--inspect"));
    assert(!install_gui_install(controller, "/dev/sdc", NULL) && !install_gui_finish(controller));
    assert(!activity->write_opens && !activity->mounts);
    if (expected == REFUSAL_PARTITIONS) {
        view.selected = install_disk_at(&view, 1);
        view.replace_partitions = true;
        scans = activity->scans;
        controller = install_gui_preflight(&view, PROFILE_CLI, -1, NULL);
        u = gui_result(controller, scans);
        assert(u.success && u.plan.sector == 512 && u.plan.root_end > u.plan.root_start);

        /* Losing an existing partition's mount information between review
         * and confirmation invalidates the whole pinned replacement. */
        assert(!unlink("block/sdc1/mounted"));
        scans = activity->scans;
        assert(install_gui_install(controller, "/dev/sdc", NULL));
        u = gui_result(controller, scans);
        assert(!u.success && u.safe_to_reselect && strstr(u.message, "disk inventory changed"));
        assert(!install_gui_finish(controller));
        install_refresh(&view, NULL);
        assert(!view.replace_partitions);
        view.selected = install_disk_at(&view, 1);
        view.replace_partitions = true;
        assert(install_preview(&view, PROFILE_CLI).refusal == REFUSAL_MOUNT_UNKNOWN);
        assert(!activity->write_opens && !activity->mounts);
    }
    install_refresh(&view, NULL);
    assert(!view.selected && !install_preview(&view, PROFILE_CLI).command[0]);
    free(view.devices);
    assert(!munmap(activity, sizeof(*activity)));
    activity = NULL;
}

static void gui_inventory_change(bool remove_disk) {
    unsigned before = open_descriptors();
    activity = mmap(NULL, sizeof(*activity), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(activity != MAP_FAILED);
    install_view_t view = {0};
    install_refresh(&view, NULL);
    assert(view.count == 2);
    install_gui_controller_t *controller = gui_preflight(&view);
    assert(!mkdir(TARGET, 0700));
    unsigned initial_scans = activity->scans;
    assert(install_gui_install(controller, "/dev/sda", NULL));
    install_gui_update_t busy = gui_result(controller, initial_scans);
    assert(!busy.success && busy.safe_to_reselect && busy.preview.refusal == REFUSAL_MOUNTPOINT);
    assert(strstr(busy.preview.advice, "/install") && !busy.preview.command[0]);
    assert(!install_gui_finish(controller) && !rmdir(TARGET));
    controller = gui_preflight(&view);
    if (remove_disk) {
        assert(!rename("block/sdc", "removed-sdc"));
    } else {
        int fd = open("block/sda/model", O_CREAT | O_EXCL | O_WRONLY, 0600);
        assert(fd >= 0 && dprintf(fd, "Replacement SSD\n") > 0 && !close(fd));
    }

    unsigned scans = activity->scans;
    assert(install_gui_install(controller, "/dev/sda", NULL));
    install_gui_update_t update = gui_result(controller, scans);
    assert(!update.success && update.safe_to_reselect && update.stage == STAGE_PLAN);
    char expected[128];
    snprintf(expected, sizeof(expected), "Failed at %s (%d): disk inventory changed",
             install_stage_name(STAGE_PLAN), INSTALL_CHANGED);
    assert(!strcmp(update.message, expected));
    assert(!install_gui_install(controller, "/dev/sda", NULL));
    assert(!install_gui_finish(controller));

    install_refresh(&view, NULL);
    assert(view.count == (remove_disk ? 1 : 2));
    controller = gui_preflight(&view);
    if (!remove_disk) assert(!strcmp(view.selected->model, "Replacement SSD"));
    assert(!install_gui_finish(controller));
    free(view.devices);
    assert(!munmap(activity, sizeof(*activity)));
    activity = NULL;
    assert(open_descriptors() == before);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "gui-refusal")) {
        gui_refusal(!strcmp(argv[2], "partitions") ? REFUSAL_PARTITIONS :
                    !strcmp(argv[2], "mounted") ? REFUSAL_MOUNTED :
                    !strcmp(argv[2], "unknown") ? REFUSAL_MOUNT_UNKNOWN : REFUSAL_MOUNTPOINT);
        return 0;
    }
    if (argc == 2 && (!strcmp(argv[1], "gui-model") || !strcmp(argv[1], "gui-count"))) {
        gui_inventory_change(!strcmp(argv[1], "gui-count"));
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "preview-check")) {
        install_view_t view = {0};
        install_refresh(&view, NULL);
        view.selected = install_disk_at(&view, 0);
        preview_result_t result = install_preview(&view, PROFILE_CLI);
        assert(!target_opens && !mounts && !syncs);
        puts(result.status);
        free(view.devices);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "preview-tests")) {
        install_view_t view = {0};
        install_refresh(&view, NULL);
        view.selected = install_disk_at(&view, 0);
        assert(view.selected && !strcmp(view.selected->name, "sda") && !view.desktop);
        assert(strstr(install_preview(&view, PROFILE_DESKTOP).status, "unavailable"));
        preview_result_t result = install_preview(&view, PROFILE_CLI);
        assert(strstr(result.status, "passed") && strstr(result.layout, "512 MiB FAT32 ESP"));
        assert(strstr(result.layout, "8192 MiB Ext2") && strstr(result.ranges, "[2048,1050624)"));
        view.devices[0].size--;
        assert(install_preview(&view, PROFILE_CLI).stale);
        install_refresh(&view, NULL);
        assert(!view.selected && !install_disk_at(&view, 1));
        view.devices[0].is_partition = true;
        assert(!install_disk_at(&view, 0));
        view.selected = view.devices;
        assert(strstr(install_preview(&view, PROFILE_CLI).status, "whole disk"));
        free(view.devices);
        assert(!target_opens && !mounts && !syncs);
        return 0;
    }
    const char *conflict = getenv("TEST_ROOT_CONFLICT");
    const char *expected_path = getenv("TEST_INVENTORY_PATH");
    if (conflict || (expected_path && argc == 4 && strcmp(argv[1], "--preflight"))) {
        assert(argc == 4);
        forbid_payload = 1;
        install_mode_t mode = !strcmp(argv[1], "--inspect") ? INSTALL_INSPECT :
                              !strcmp(argv[1], "--verify-all") ? INSTALL_VERIFY_ALL :
                              !strcmp(argv[1], "--verify") ? INSTALL_VERIFY : INSTALL_VERIFY_ESP;
        install_request_t request = {.mode = mode, .disk = argv[3]};
        install_result_t r = install_run(&request, NULL, NULL);
        root_result(&r, CHECK_NOT_RUN);
        assert(r.state == DISK_UNCHANGED);
        if (conflict) {
            assert(r.error == INSTALL_ROOT && r.stage == STAGE_RESOLVE);
            assert(!strcmp(r.root_path, "/dev/sda2") && !strcmp(r.root_conflict_path, conflict));
            assert(r.root_extra_matches == strtoul(getenv("TEST_ROOT_EXTRA"), NULL, 10));
        } else {
            assert(r.error == INSTALL_UNSAFE && r.stage == STAGE_PLAN);
            assert(!strcmp(r.inventory_path, expected_path));
        }
        int rc = installer_main(argc, argv);
        assert(!target_opens && !mounts && !unmounts && !syncs && !payload_reads && !prepared);
        return rc;
    }
    if (expected_path && argc > 1 && !strcmp(argv[1], "--preflight")) {
        install_request_t request = {.mode = INSTALL_PREFLIGHT, .disk = "/dev/sda"};
        install_result_t r = install_run(&request, NULL, NULL);
        assert(r.stage == STAGE_PLAN && r.state == DISK_UNCHANGED);
        assert(r.error == (*expected_path ? INSTALL_UNSAFE : INSTALL_ENUMERATION));
        assert(!strcmp(r.inventory_path, expected_path));
    }
    late_node = getenv("TEST_LATE_NODE");
    if (late_node) {
        unsigned before = open_descriptors();
        int rc;
        if (!strcmp(argv[1], "--pinned")) {
            device_t *snapshot;
            int count = install_enumerate(&snapshot, NULL);
            assert(count >= 2);
            install_request_t request = {.mode = INSTALL_UEFI, .disk = "/dev/sda", .confirm_erase = "/dev/sda"};
            install_result_t r = install_run_checked(&request, NULL, NULL, snapshot, count);
            assert(r.error == INSTALL_CHANGED && r.stage == STAGE_PREFLIGHT);
            assert(r.state == DISK_UNCHANGED && r.cleanup == CLEANUP_OK);
            free(snapshot);
            rc = 1;
        } else rc = installer_main(argc, argv);
        assert(rc == 1 && prepared && target_opens == (strcmp(argv[1], "--preflight") != 0));
        assert(open_descriptors() == before && !mounts && !unmounts && !syncs);
        assert(access(TARGET, F_OK) && errno == ENOENT);
        if (reserved) {
            assert(fcntl(image_fd, F_GETFD) == -1 && errno == EBADF);
            int fd = open("target.img", O_RDWR);
            assert(fd >= 0 && !flock(fd, LOCK_EX | LOCK_NB) && !close(fd));
        }
        return rc;
    }
    esp_image = getenv("TEST_ESP_IMAGE");
    if (esp_image && !strcmp(argv[1], "--verify-all")) return verify_all(argc, argv);
    if (esp_image) {
        effective_uid = 1000;
        unsigned before = open_descriptors();
        install_request_t request = {.mode = INSTALL_VERIFY_ESP, .disk = argv[3]};
        install_result_t r = install_run(&request, NULL, NULL);
        assert(r.root.check.status == CHECK_NOT_RUN && r.root.commit == IDENTITY_UNCHECKED &&
               r.root.inspection == INSPECT_UNKNOWN && r.root.files == FILES_UNCHECKED &&
               r.root.fstab == FSTAB_UNCHECKED && r.state == DISK_UNCHANGED);
        const char *expected = getenv("TEST_ESP_RESULT");
        assert(expected);
        if (!strcmp(expected, "skip")) assert(r.error && r.esp.check.status == CHECK_NOT_RUN);
        else {
            assert(r.esp.check.stage == r.stage && r.esp.check.error == r.error);
            if (!strcmp(expected, "match")) {
                assert(r.esp.check.status == CHECK_MATCH && !r.error && r.esp.cause == ESP_OK);
            } else if (!strcmp(expected, "error")) {
                assert(r.esp.check.status == CHECK_ERROR && r.error);
                if (r.error == INSTALL_ESP_ERROR) assert(r.esp.cause == ESP_READ);
            } else {
                assert(r.esp.check.status == CHECK_MISMATCH && r.esp.cause == ESP_MISMATCH);
                assert(r.error == INSTALL_ESP_ERROR && r.stage == STAGE_VERIFY_ESP);
                if (!strcmp(expected, "metadata")) assert(!r.esp.mismatch);
                else assert(r.esp.mismatch && !strcmp(r.esp.mismatch, expected));
            }
        }
        assert(open_descriptors() == before && target_opens == (getenv("TEST_NO_OPEN") ? 0 : 1));
        target_opens = 0;
        int rc = installer_main(argc, argv);
        assert(open_descriptors() == before);
        assert(target_opens == (getenv("TEST_NO_OPEN") ? 0 : 1));
        assert(!mounts && !unmounts && !syncs);
        return rc;
    }
    if (argc == 2 && !strcmp(argv[1], "verify-tests")) {
        verification_tests();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "inspect-tests")) {
        inspection_tests();
        return 0;
    }
    if (argc > 1) {
        if (argc == 4 && (!strcmp(argv[1], "--inspect") || !strcmp(argv[1], "--verify"))) {
            inspecting = 1;
            struct stat st;
            if (!lstat("inspected/" INSTALL_COMMIT_PATH, &st)) marker_inode = st.st_ino;
            if (getenv("TEST_TABLE_IO")) {
                assert(!lstat("inspected/" INSTALL_FSTAB_PATH, &st));
                unreadable = st.st_ino;
            }
        }
        int rc = installer_main(argc, argv);
        if (inspecting) {
            int expected = getenv("TEST_NO_MOUNT") ? 0 : 1;
            assert(mounts == expected && unmounts == expected && !syncs && !unreadable);
        } else assert(!mounts && !unmounts && !syncs);
        assert(!target_opens);
        return rc;
    }
    char *install[] = {"szpontinstall", "--install", "--disk", "/dev/sda", "--confirm-erase", "/dev/sda", NULL};
    effective_uid = 1000;
    assert(installer_main(6, install) == 1 && !target_opens);
    effective_uid = 0;
    boot_readers();
    capacity_tests();
    source_failures();
    install_manifest_t *m = install_manifest_load(PROFILE_CLI);
    assert(m && !lookup(m, m->count, "tmp/session"));
    assert(!lookup(m, m->count, INSTALL_COMMIT_PATH));
    const char *dirs[] = {"dev", "proc", "sys", "tmp", "run", "rescue", "mnt", "var/run"};
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(*dirs); i++) {
        const entry_t *dir = lookup(m, m->count, dirs[i]);
        assert(dir && dir->kind == 'd');
    }
    const entry_t *found = lookup(m, m->count, "lib/libpthread.so");
    assert(found);
    unsigned link_index = found - m->entries;
    entry_t *link = &m->entries[link_index];
    assert(valid_entry(m, link_index));
    link->path[strlen(link->path) + 1] = 'x';
    assert(!valid_entry(m, link_index));
    link->path[strlen(link->path) + 1] = 0;
    link->link[sizeof(link->link) - 2] = 'x';
    assert(!valid_entry(m, link_index));
    link->link[sizeof(link->link) - 2] = 0;
    assert(valid_entry(m, link_index));
    entry_t first = m->entries[0];
    strcpy(m->entries[0].path, "..");
    assert(!valid_entry(m, 0));
    m->entries[0] = first;
    m->entries[0].kind = 'l';
    strcpy(m->entries[0].link, "/");
    assert(!valid_entry(m, 1));
    m->entries[0] = first;
    assert(!mkdir("target", 0700));
    assert(!populate(m, "live", "target", false, NULL, NULL));
    assert(!populate(m, "live", "target", true, NULL, NULL));
    metadata_tests(m);
    commit_tests(m);
    int fd = open("target/bin/sh", O_WRONLY);
    assert(fd >= 0 && write(fd, "!", 1) == 1 && !close(fd));
    assert(populate(m, "live", "target", true, NULL, NULL) < 0);
    short_write = 1;
    assert(stream(lookup(m, m->count, "bin/sh"), "live/bin/sh", "partial") < 0);
    assert(!mkdir("unsafe", 0700) && !symlink("../live/bin", "unsafe/bin"));
    assert(populate(m, "live", "unsafe", false, NULL, NULL) < 0);
    free(m);
    puts("PASS deployment: metadata, streaming, corruption, capacity, short write and path isolation");
    return 0;
}
