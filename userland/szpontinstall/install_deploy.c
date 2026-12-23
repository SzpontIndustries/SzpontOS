#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include "install_deploy.h"
#include "install_crc32.h"
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#define TARGET "/install"
#ifndef LIVE_ROOT
#define LIVE_ROOT ""
#endif
#define MANIFEST "/etc/szpontinstall.manifest"
#define FSTAB "etc/fstab"

/* Little-endian USTAR metadata from scripts/make_initramfs.py. */
typedef struct {
    uint32_t size, crc;
    uint16_t mode, uid, gid;
    char kind, path[256], link[104], reserved;
} entry_t;
_Static_assert(sizeof(entry_t) == 376, "deployment record layout");

struct install_manifest {
    unsigned count;
    uint64_t bytes, blocks;
    entry_t entries[];
};

static int fail(const char *what, const char *path) {
    fprintf(stderr, "szpontinstall: %s: %s\n", path, what);
    return -1;
}

static int io_failure(const char *what, const char *path) {
    fprintf(stderr, "szpontinstall: %s: %s: %s\n", path, what, strerror(errno));
    return -1;
}

static bool read_exact(int fd, void *data, size_t size) {
    uint8_t *p = data;
    while (size) {
        ssize_t n = read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        size -= n;
        p += n;
    }
    return true;
}

static const entry_t *lookup(const install_manifest_t *m, unsigned end, const char *path) {
    unsigned start = 0;
    while (start < end) {
        unsigned mid = start + (end - start) / 2;
        int cmp = strcmp(m->entries[mid].path, path);
        if (!cmp) return &m->entries[mid];
        if (cmp < 0) start = mid + 1;
        else end = mid;
    }
    return NULL;
}

/* Strict ordering and an earlier directory record for every parent ensure
 * no destination ever traverses a manifest link. Never reuse existing nodes. */
static bool valid_entry(const install_manifest_t *m, unsigned i) {
    const entry_t *e = &m->entries[i];
    if (e->reserved || e->mode > 07777 || e->path[255] || e->link[103] || !e->path[0] ||
        e->path[0] == '/' || strlen(e->path) + sizeof(TARGET "/") > 256 ||
        (i && strcmp(e[-1].path, e->path) >= 0)) return false;
    if (e->kind != 'd' && e->kind != 'f' && e->kind != 'l') return false;
    if (!strcmp(e->path, FSTAB)) return false;
    if ((e->kind == 'l') != !!e->link[0] || (e->kind != 'f' && (e->size || e->crc))) return false;
    const char *runtime[] = {"dev", "proc", "sys", "tmp", "mnt", "run", "var/run"};
    for (unsigned j = 0; j < sizeof(runtime) / sizeof(*runtime); j++) {
        size_t n = strlen(runtime[j]);
        if (!strncmp(e->path, runtime[j], n) && (e->path[n] == '/' || (!e->path[n] && e->kind != 'd')))
            return false;
    }
    char parent[256];
    strcpy(parent, e->path);
    char *leaf = strrchr(parent, '/');
    if (leaf) {
        *leaf++ = 0;
        const entry_t *dir = lookup(m, i, parent);
        if (!dir || dir->kind != 'd') return false;
    } else leaf = parent;
    return *leaf && strlen(leaf) < 128 && strcmp(leaf, ".") && strcmp(leaf, "..");
}

static int check_entry(const entry_t *e, const char *path, bool installed) {
    struct stat st;
    if (lstat(path, &st)) return io_failure("cannot inspect entry", path);
    if (e->kind == 'l') {
        char link[104];
        ssize_t len = readlink(path, link, sizeof(link));
        if (!S_ISLNK(st.st_mode) || len != (ssize_t)strlen(e->link) || memcmp(link, e->link, len))
            return fail("symlink verification failed", path);
        return 0;
    }
    if (e->kind == 'd' ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode) || st.st_size != e->size)
        return fail("type or size differs from manifest", path);
    if (installed && ((st.st_mode & 07777) != e->mode || st.st_uid != e->uid || st.st_gid != e->gid))
        return fail("mode or owner verification failed", path);
    return 0;
}

static int stream(const entry_t *e, const char *path, const char *output);

static int validate(install_manifest_t *m, const char *source) {
    for (unsigned i = 0; i < m->count; i++) {
        entry_t *e = &m->entries[i];
        if (!valid_entry(m, i)) {
            fprintf(stderr, "szpontinstall: invalid manifest entry %u\n", i + 1);
            return -1;
        }
        char path[256];
        if (snprintf(path, sizeof(path), "%s/%s", source, e->path) >= 256) return fail("path too long", e->path);
        if (check_entry(e, path, false) || (e->kind == 'f' && stream(e, path, NULL))) return -1;
        m->bytes += e->size;
        /* Prepared Ext2 uses 4K blocks and 1024 pointers per indirect block.
         * Allow a directory block per entry plus indirect addressing overhead. */
        uint64_t data = (e->size + 4095ULL) / 4096;
        m->blocks += 1 + data + (data > 12 ? 3 + data / 1024 : 0);
    }
    const char *required[] = {"bin/init", "bin/sh", "lib/libc.so", "lib/libm.so", "etc/rc", "etc/ttys",
                              "dev", "proc", "sys", "mnt", "tmp", "var/run"};
    for (unsigned i = 0; i < sizeof(required) / sizeof(*required); i++) {
        const entry_t *e = lookup(m, m->count, required[i]);
        if (!e || (i < 6 && e->kind == 'd') || (i < 2 && (e->kind != 'f' || !(e->mode & 0111) || !e->size)))
            return fail("missing or invalid required manifest entry", required[i]);
    }
    return 0;
}

static install_manifest_t *load(const char *path, const char *source) {
    struct { char magic[8]; uint32_t count, crc; } header;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        io_failure("cannot open manifest", path);
        return NULL;
    }
    install_manifest_t *m = NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || !read_exact(fd, &header, sizeof(header)) ||
        memcmp(header.magic, "SZDEP001", 8) || !header.count || header.count > 32768 ||
        st.st_size != (off_t)(sizeof(header) + header.count * sizeof(entry_t))) goto invalid;
    size_t size = header.count * sizeof(entry_t);
    m = calloc(1, sizeof(*m) + size);
    if (!m || !read_exact(fd, m->entries, size) || install_crc32(0, m->entries, size) != header.crc) goto invalid;
    close(fd);
    m->count = header.count;
    if (!validate(m, source)) return m;
    free(m);
    return NULL;
invalid:
    close(fd);
    free(m);
    fail("cannot load manifest: invalid header, length or checksum", path);
    return NULL;
}

install_manifest_t *install_manifest_load(void) {
    return load(LIVE_ROOT MANIFEST, LIVE_ROOT);
}

/* Without an output path this is the read-only verification pass. */
static int stream(const entry_t *e, const char *path, const char *output) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return io_failure("open for reading", path);
    int out = -1, rc = -1;
    if (output) {
        out = open(output, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (out < 0) { io_failure("create file", output); goto done; }
    }
    uint8_t buffer[16384];
    uint32_t crc = 0, left = e->size;
    while (left) {
        size_t n = left < sizeof(buffer) ? left : sizeof(buffer);
        if (!read_exact(fd, buffer, n)) { fail("read failed or unexpected EOF", path); goto done; }
        crc = install_crc32(crc, buffer, n);
        if (output) {
            ssize_t written;
            do written = write(out, buffer, n); while (written < 0 && errno == EINTR);
            if (written < 0) { io_failure("write failed", output); goto done; }
            if ((size_t)written != n) { fail("short write", output); goto done; }
        }
        left -= n;
    }
    if (crc != e->crc || read(fd, buffer, 1) != 0) fail("content verification failed", path);
    else rc = 0;
done:
    if (out >= 0 && close(out)) rc = io_failure("close after write", output);
    if (close(fd)) rc = io_failure("close after read", path);
    return rc;
}

static int populate(const install_manifest_t *m, const char *source, const char *root, bool verify) {
    char path[256], src[256];
    for (unsigned i = 0; i < m->count; i++) {
        const entry_t *e = &m->entries[i];
        if (snprintf(path, sizeof(path), "%s/%s", root, e->path) >= 256) return fail("path too long", e->path);
        if (verify) {
            if (check_entry(e, path, true) || (e->kind == 'f' && stream(e, path, NULL))) return -1;
        } else if (e->kind == 'd') {
            if (mkdir(path, 0700)) return io_failure("create directory", path);
        } else if (e->kind == 'l') {
            if (symlink(e->link, path)) return io_failure("create symlink", path);
        } else {
            if (snprintf(src, sizeof(src), "%s/%s", source, e->path) >= 256) return fail("path too long", e->path);
            if (stream(e, src, path)) return -1;
        }
        if ((i + 1) % 100 == 0 || i + 1 == m->count)
            printf("%s: %u/%u entries\n", verify ? "Verified" : "Copied", i + 1, m->count);
    }
    /* Keep directories private until all descendants have been created. */
    if (!verify) for (unsigned i = m->count; i; i--) {
        const entry_t *e = &m->entries[i - 1];
        if (e->kind == 'l') continue;
        if (snprintf(path, sizeof(path), "%s/%s", root, e->path) >= 256) return fail("path too long", e->path);
        if (chown(path, e->uid, e->gid) || chmod(path, e->mode)) return io_failure("set owner/mode", path);
    }
    return 0;
}

typedef struct {
    entry_t entry;
    char text[80];
} fstab_t;

static bool make_fstab(fstab_t *table, const install_root_t *root) {
    if (!root || !memcmp(root->ext2_uuid, (uint8_t[16]){0}, 16) || root->partuuid[36]) return false;
    bool nonzero = false;
    for (unsigned i = 0; i < 36; i++) {
        char c = root->partuuid[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else {
            if (!c || !strchr("0123456789abcdefABCDEF", c)) return false;
            if (c != '0') nonzero = true;
        }
    }
    if (!nonzero) return false;
    int n = snprintf(table->text, sizeof(table->text), "PARTUUID=%s / ext2 rw 0 1\n", root->partuuid);
    if (n <= 0 || (size_t)n >= sizeof(table->text)) return false;
    table->entry = (entry_t){.path = FSTAB, .kind = 'f', .mode = 0644, .size = n,
                             .crc = install_crc32(0, table->text, n)};
    return true;
}

static int deploy_fstab(const fstab_t *table, const char *path, bool verify) {
    const entry_t *e = &table->entry;
    if (verify) {
        if (check_entry(e, path, true)) return -1;
        return stream(e, path, NULL);
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return io_failure("create fstab", path);
    ssize_t written;
    do written = write(fd, table->text, e->size); while (written < 0 && errno == EINTR);
    int rc = written == (ssize_t)e->size ? 0 : fail("fstab write failed", path);
    if (close(fd)) return io_failure("close fstab", path);
    if (rc) return rc;
    if (chown(path, e->uid, e->gid) || chmod(path, e->mode)) return io_failure("set owner/mode", path);
    return 0;
}

static int mounted_pass(const install_manifest_t *m, const install_root_t *root, const fstab_t *table, bool verify) {
    struct statfs fs;
    if (statfs(TARGET, &fs)) return io_failure("statfs", TARGET);
    if (fs.f_type != 0xef53 || fs.f_bsize != 4096 || memcmp(&fs.f_fsid, root->ext2_uuid, sizeof(fs.f_fsid)) ||
        !!(fs.f_flags & MS_RDONLY) != verify) return fail("unexpected Ext2 identity or mount mode", TARGET);
    /* One extra inode, one data block and room for a directory expansion. */
    if (!verify && (fs.f_bavail < m->blocks + 2 || fs.f_ffree < m->count + 1))
        return fail("insufficient space or free inodes for system", TARGET);
    if (populate(m, LIVE_ROOT, TARGET, verify)) return -1;
    if (deploy_fstab(table, TARGET "/" FSTAB, verify)) return -1;
    if (verify) return 0;
    int fd = open(TARGET, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return io_failure("open for sync", TARGET);
    int rc = fsync(fd) ? io_failure("filesystem sync", TARGET) : 0;
    return close(fd) ? io_failure("close after sync", TARGET) : rc;
}

int install_deploy(const install_manifest_t *m, const char *device, const install_root_t *root) {
    fstab_t table;
    if (!make_fstab(&table, root)) return fail("invalid root identity", FSTAB);
    /* statfs exposes only the first eight UUID bytes. Check the complete
     * superblock identity before even a writable mount can modify metadata. */
    uint8_t sb[120];
    struct stat st;
    int fd = open(device, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return io_failure("open prepared partition", device);
    bool matches = !fstat(fd, &st) && S_ISBLK(st.st_mode) &&
                   pread(fd, sb, sizeof(sb), 1024) == (ssize_t)sizeof(sb) &&
                   sb[56] == 0x53 && sb[57] == 0xef && !memcmp(sb + 104, root->ext2_uuid, 16);
    if (close(fd) || !matches) return fail("cannot verify prepared Ext2 UUID", device);
    if (mkdir(TARGET, 0700)) return io_failure("create private mountpoint", TARGET);
    int rc = -1;
    for (int pass = 0; pass < 2; pass++) {
        printf("%s %lu bytes on %s...\n", pass ? "Verifying" : "Deploying", (unsigned long)m->bytes + table.entry.size, device);
        if (mount(device, TARGET, "ext2", pass ? MS_RDONLY : 0, NULL)) {
            rc = io_failure("mount Ext2", device);
            break;
        }
        rc = mounted_pass(m, root, &table, pass != 0);
        if (umount(TARGET)) return io_failure("unmount failed; check mount before retry", TARGET);
        if (rc) break;
    }
    return rmdir(TARGET) ? io_failure("remove mountpoint", TARGET) : rc;
}
