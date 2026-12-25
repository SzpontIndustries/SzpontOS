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
#define HOME_ID "abcdef01-2345-6789-abcd-0123456789ac"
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
        struct root_entry *snapshot = NULL;
        struct root_device r = find_root_device(id, &snapshot);
        free_inventory(snapshot);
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
    for (int i = 0; i < 4; i++) {
        assert(!mkdir(names[i], 0700) && !chdir(names[i]));
        put("size", "134217728\n");
        if (i) put("partition_generation", "7\n");
        assert(!chdir(".."));
    }
    assert(!chdir(".."));
    put(BLOCK_ROOT "/system/start", "1048576\n");
    put(BLOCK_ROOT "/system/size", "33554432\n");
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
    put(BLOCK_ROOT "/leaf/partition_generation", NULL);
    put(BLOCK_ROOT "/leaf/size", "4096\n");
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
    put(parent, "other7");
    put(uuid, HOME_ID);
    struct root_entry *snapshot = NULL;
    assert(find_root_device(ID, &snapshot).status == ROOT_FOUND);
    assert(recheck_boot_devices(snapshot, ID, HOME_ID).status == ROOT_INCOMPLETE);
    free_inventory(snapshot);
    snapshot = NULL;
    put(parent, "disk9");
    put(BLOCK_ROOT "/leaf/start", "34603008");
    put(BLOCK_ROOT "/leaf/size", "99612672");
    assert(find_root_device(ID, &snapshot).status == ROOT_FOUND);
    reverse = 1;
    struct root_device pair = recheck_boot_devices(snapshot, ID, HOME_ID);
    assert(pair.status == ROOT_FOUND && !strcmp(pair.home_path, "/dev/leaf"));
    put(BLOCK_ROOT "/disk9/partition_generation", "8");
    assert(recheck_boot_devices(snapshot, ID, HOME_ID).status == ROOT_INCOMPLETE);
    put(BLOCK_ROOT "/disk9/partition_generation", "7");
    put(BLOCK_ROOT "/leaf/size", "99612671");
    assert(recheck_boot_devices(snapshot, ID, HOME_ID).status == ROOT_INCOMPLETE);
    free_inventory(snapshot);
    puts("PASS root device inventory, order, ambiguity and retries");
    return 0;
}
