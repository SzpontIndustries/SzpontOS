#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../../libc/ldso/cache.h"

static Cache cache;

static bool read_exact(int fd, uint64_t offset, void *dst, uint64_t size) {
    while (size) {
        ssize_t n = pread(fd, dst, size, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        dst = (char *)dst + n;
        offset += n;
        size -= n;
    }
    return true;
}

static int display(void) {
    int fd = open(&CACHE_PATH[1], O_RDONLY);
    if (fd < 0) { perror(CACHE_PATH); return 1; }
    off_t len = lseek(fd, 0, SEEK_END);
    bool ok = len > 0 && (size_t)len <= sizeof(cache) && read_exact(fd, 0, &cache, len) && valid_cache(&cache, len);
    close(fd);
    if (!ok) { fprintf(stderr, "ldconfig: invalid %s\n", CACHE_PATH); return 1; }
    printf("%u libraries in %s\n", cache.count, CACHE_PATH);
    for (unsigned i = 0; i < cache.count; ++i) {
        CacheEntry *e = cache.entries + i;
        printf("%s => %s%s\n", e->name, dirs[e->dir], e->file);
    }
    return 0;
}

static int scan(unsigned dir) {
    const char *path = dirs[dir] + 1;
    DIR *d = opendir(path);
    if (!d) return dir && errno == ENOENT ? 0 : -1;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            int err = errno;
            if (closedir(d)) return -1;
            errno = err;
            return err ? -1 : 0;
        }
        const char *file = de->d_name;
        if (!component(file) || !strstr(file, ".so")) continue;
        char full[272], soname[256];
        snprintf(full, sizeof(full), "%s%s", path, file);
        struct stat st;
        if (lstat(full, &st)) { closedir(d); return -1; }
        if (!S_ISREG(st.st_mode) || st.st_size <= 0) continue;
        int fd = open(full, O_RDONLY);
        if (fd < 0) { closedir(d); return -1; }
        bool ok = scan_so(fd, st.st_size, soname);
        close(fd);
        if (!ok) continue;
        if (cache.count == CACHE_LIMIT) { closedir(d); errno = EOVERFLOW; return -1; }
        CacheEntry *e = cache.entries + cache.count++;
        e->size = st.st_size;
        e->dir = dir;
        strcpy(e->file, file);
        strcpy(e->name, *soname ? soname : file);
    }
}

static int compare(const void *a, const void *b) {
    const CacheEntry *x = a, *y = b;
    int order = strcmp(x->name, y->name);
    if (order) return order;
    if (x->dir != y->dir) return (int)x->dir - (int)y->dir;
    int exact = !!strcmp(x->file, x->name) - !!strcmp(y->file, y->name);
    return exact ? exact : strcmp(y->file, x->file);
}

static int publish(void) {
    qsort(cache.entries, cache.count, sizeof(CacheEntry), compare);
    cache.magic = CACHE_MAGIC;
    cache.version = CACHE_VERSION;
    cache.checksum = checksum(&cache);
    size_t left = __builtin_offsetof(Cache, entries) + cache.count * sizeof(CacheEntry);
    char tmp[] = "etc/ld.so.cache.XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    const char *p = (void *)&cache;
    while (left) {
        ssize_t n = write(fd, p, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        p += n;
        left -= n;
    }
    bool ok = !left && !fchmod(fd, 0644) && !fsync(fd);
    if (close(fd) == 0 && ok && !rename(tmp, &CACHE_PATH[1])) return 0;
    int error = errno;
    unlink(tmp);
    errno = error;
    return -1;
}

int main(int argc, char **argv) {
#ifndef BUILD_ROOTFS_CACHE
    if (chdir("/")) { perror("/"); return 1; }
#endif
    if (argc == 2 && !strcmp(argv[1], "-p")) return display();
    if (argc != 1) { fprintf(stderr, "usage: ldconfig [-p]\n"); return 2; }
    for (unsigned i = 0; i < sizeof(dirs)/sizeof(*dirs); ++i)
        if (scan(i)) { perror(dirs[i]); return 1; }
    if (publish()) { perror(CACHE_PATH); return 1; }
    return 0;
}
