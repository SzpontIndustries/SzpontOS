#define _DEFAULT_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* Real attribute files, deterministic directory order and injected late EIO. */
#define BLOCK_ROOT "root-block"
#define ID "abcdef01-2345-6789-abcd-0123456789ab"
#define UPPER "ABCDEF01-2345-6789-ABCD-0123456789AB"
static const char *names[] = {"system", "disk9", "other7", "leaf"};
static int reverse, index_in_scan, scans, sleeps, fail_eof;

static DIR *open_scan(const char *path) {
    scans++;
    index_in_scan = 0;
    return opendir(path);
}

static struct dirent *next_device(DIR *dir) {
    static struct dirent entry;
    (void)dir;
    if (index_in_scan == 4) {
        if (fail_eof) errno = EIO;
        return NULL;
    }
    strcpy(entry.d_name, names[reverse ? 3 - index_in_scan : index_in_scan]);
    index_in_scan++;
    return &entry;
}

static int delay(unsigned usec) {
    assert(usec == 100000);
    sleeps++;
    return 0;
}

#define opendir open_scan
#define readdir next_device
#define usleep delay
#include "userland/init/root_device.h"

static void put(const char *path, const char *value) {
    if (!value) {
        assert(!unlink(path) || errno == ENOENT);
        return;
    }
    FILE *f = fopen(path, "wb");
    assert(f && fputs(value, f) >= 0 && !fclose(f));
}

static void check(const char *id, int status, const char *path, const char *reason) {
    for (reverse = 0; reverse <= 1; reverse++) {
        scans = sleeps = 0;
        struct root_device r = find_root_device(id);
        assert((int)r.status == status);
        assert(scans == (status == ROOT_MISSING ? 20 : 1) && sleeps == scans - 1);
        if (path) assert(!strcmp(r.path, path));
        if (reason) assert(r.reason && strstr(r.reason, reason));
        if (fail_eof) assert(r.error == EIO);
    }
}

int main(void) {
    check(ID, ROOT_SCAN_ERROR, NULL, NULL);
    assert(!mkdir(BLOCK_ROOT, 0700) && !chdir(BLOCK_ROOT));
    for (int i = 0; i < 4; i++) assert(!mkdir(names[i], 0700));
    assert(!chdir(".."));
    put(BLOCK_ROOT "/system/parent", "disk9\n");
    put(BLOCK_ROOT "/system/partition", "2\n");
    put(BLOCK_ROOT "/system/partuuid", UPPER "\n");
    put(BLOCK_ROOT "/disk9/partition_table", "gpt\n");
    put(BLOCK_ROOT "/leaf/partition_table", "unrecognized\n");
    const char *table = BLOCK_ROOT "/other7/partition_table";
    const char *bad[] = {NULL, "", "\n", "gpt\njunk", "gpt\r\n", "future", "unknown",
                         "gpt                                                             ",
                         "stale", "io-error", "incomplete"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        put(table, bad[i]);
        check(ID, ROOT_INCOMPLETE, "/dev/other7", i >= 8 ? bad[i] : "partition");
    }
    put(table, NULL);
    assert(!mkdir(table, 0700));
    check(ID, ROOT_INCOMPLETE, "/dev/other7", "cannot read");
    assert(!rmdir(table));
    put(table, "rejected\n");
    check(ID, ROOT_FOUND, "/dev/system", NULL);
    fail_eof = 1;
    check(ID, ROOT_SCAN_ERROR, NULL, NULL);
    fail_eof = 0;
    check("abcd1234-01", ROOT_MISSING, NULL, NULL);

    put(BLOCK_ROOT "/leaf/partition_table", NULL);
    put(BLOCK_ROOT "/leaf/start", "2048\n");
    check(ID, ROOT_INCOMPLETE, "/dev/leaf", "parent");
    put(BLOCK_ROOT "/leaf/partition", "1\n");
    put(table, "mbr\n");
    const char *parent = BLOCK_ROOT "/leaf/parent", *uuid = BLOCK_ROOT "/leaf/partuuid";
    put(parent, "other7\n");
    check(ID, ROOT_FOUND, "/dev/system", NULL);
    put(uuid, "abcd1234-01\n");
    check("ABCD1234-01", ROOT_FOUND, "/dev/leaf", NULL);
    put(table, "gpt-degraded\n");
    check(ID, ROOT_INCOMPLETE, "/dev/leaf", "PARTUUID");
    put(table, "gpt\n");
    put(uuid, NULL);
    check(ID, ROOT_INCOMPLETE, "/dev/leaf", "PARTUUID");
    put(uuid, "00000000-0000-0000-0000-000000000000");
    check(ID, ROOT_INCOMPLETE, "/dev/leaf", "PARTUUID");
    put(uuid, ID "\ntrailing");
    check(ID, ROOT_INCOMPLETE, "/dev/leaf", "PARTUUID");
    put(uuid, ID);
    check(ID, ROOT_AMBIGUOUS, NULL, NULL);
    put(parent, "missing");
    check(ID, ROOT_INCOMPLETE, "/dev/leaf", "parent");
    put(parent, "system");
    check(ID, ROOT_INCOMPLETE, "/dev/leaf", "parent");
    puts("PASS root device inventory, order, ambiguity and retries");
    return 0;
}
