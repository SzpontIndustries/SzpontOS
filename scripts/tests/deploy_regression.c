#define _DEFAULT_SOURCE 1
#include <assert.h>
#include <sys/statfs.h>
#include <unistd.h>

static int short_write;
static ssize_t test_write(int fd, const void *data, size_t size) {
    return write(fd, data, short_write ? size - 1 : size);
}

static int no_space(struct statfs *stats) {
    *stats = (struct statfs){.f_type = 0xef53, .f_bsize = 4096, .f_ffree = 1000};
    return 0;
}

#define statfs(path, stats) no_space(stats)
#define write test_write
#include "userland/bin/install_deploy.c"
#undef write

int main(void) {
    install_manifest_t *m = load("manifest", "live");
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
    assert(!unlink("live/bin/sh") && !load("manifest", "live"));
    free(m);
    puts("PASS deployment: metadata, streaming, corruption, capacity, short write and path isolation");
    return 0;
}
