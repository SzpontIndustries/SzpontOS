#ifndef SZPONT_ROOT_DEVICE_H
#define SZPONT_ROOT_DEVICE_H

#include <dirent.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "../lib/libszpontinstall/block_identity.h"
#include "../lib/libszpontinstall/install_identity_status.h"

static inline identity_status_t boot_volume_uuid(const char *device, uint8_t uuid[16]) {
    uint8_t sb[120];
    struct stat st;
    int fd = open(device, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return IDENTITY_IO;
    bool ok = !fstat(fd, &st) && S_ISBLK(st.st_mode) &&
              pread(fd, sb, sizeof(sb), 1024) == (ssize_t)sizeof(sb);
    if (close(fd) || !ok) return IDENTITY_IO;
    if (sb[56] != 0x53 || sb[57] != 0xef) return IDENTITY_INVALID;
    memcpy(uuid, sb + 104, 16);
    return IDENTITY_VALID;
}

struct root_device {
    enum { ROOT_MISSING, ROOT_FOUND, ROOT_AMBIGUOUS, ROOT_SCAN_ERROR, ROOT_INCOMPLETE } status;
    char path[sizeof("/dev/") + BLOCK_NAME_SIZE];
    char home_path[sizeof("/dev/") + BLOCK_NAME_SIZE];
    bool healthy_gpt;
    const char *reason;
    int error;
};

struct root_entry {
    struct root_entry *next;
    char name[BLOCK_NAME_SIZE];
    const char *table; /* Only whole disks have a table. */
    char parent[BLOCK_NAME_SIZE], uuid[37];
    uint64_t generation, number, start, size;
};

static void free_inventory(struct root_entry *list) {
    while (list) {
        struct root_entry *next = list->next;
        free(list);
        list = next;
    }
}

static struct root_device reject_entry(const char *name, const char *reason) {
    struct root_device result = {.status = ROOT_INCOMPLETE, .reason = reason};
    snprintf(result.path, sizeof(result.path), "/dev/%s", name);
    return result;
}

static struct root_device scan_root(DIR *devices, const char *partuuid, const char *home_uuid,
                                    struct root_entry **list) {
    for (;;) {
        errno = 0; /* Optional attributes can leave ENOENT at normal EOF. */
        struct dirent *entry = readdir(devices);
        if (!entry) {
            if (errno) return (struct root_device){.status = ROOT_SCAN_ERROR, .error = errno};
            break;
        }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (!block_valid_name(name)) return reject_entry("?", "invalid device name");
        /* Canonical order makes snapshots independent of readdir order. */
        struct root_entry **slot = list;
        while (*slot && strcmp((*slot)->name, name) < 0) slot = &(*slot)->next;
        if (*slot && !strcmp((*slot)->name, name)) return reject_entry(name, "duplicate device name");
        struct root_entry *d = calloc(1, sizeof(*d));
        if (!d) return (struct root_device){.status = ROOT_SCAN_ERROR, .error = ENOMEM};
        d->next = *slot;
        *slot = d;
        strcpy(d->name, name);
        inventory_read_t inventory = {0};
        partition_attrs_t a;
        bool partition = partition_attrs(name, &inventory, &a);
        d->size = decimal(attribute(name, "size", &inventory).text, UINT64_MAX / 512);
        if (inventory.failed) return reject_entry(name, "cannot read partition attributes");
        if (!d->size) return reject_entry(name, "missing or invalid size");
        if (partition) {
            if (!block_valid_name(a.parent.text)) return reject_entry(name, "invalid parent disk");
            strcpy(d->parent, a.parent.text);
            d->number = decimal(a.number.text, 8192);
            d->start = decimal(a.start.text, UINT64_MAX / 512);
            if (!d->number || !d->start) return reject_entry(name, "invalid partition number or start");
            if (a.uuid.state != ABSENT) {
                if (a.uuid.state != PRESENT || strlen(a.uuid.text) >= sizeof(d->uuid))
                    return reject_entry(name, "invalid PARTUUID");
                strcpy(d->uuid, a.uuid.text);
            }
            continue;
        }
        attribute_t table = attribute(name, "partition_table", &inventory);
        if (table.state == ABSENT) return reject_entry(name, "missing partition_table");
        if (table.state == READ_ERROR) return reject_entry(name, "cannot read partition_table");
        if (table.state == INVALID) return reject_entry(name, "invalid partition_table");
        const table_status_t *status = table_status(table.text);
        if (status->identity_error) return reject_entry(name, status->identity_error);
        d->table = status->name;
        d->generation = decimal(attribute(name, "partition_generation", &inventory).text, UINT64_MAX);
        if (!d->generation) return reject_entry(name, "missing or invalid partition_generation");
    }

    /* Resolve parents only against disks seen in this complete enumeration. */
    const struct root_entry *root = NULL, *home = NULL;
    bool ambiguous = false;
    for (struct root_entry *p = *list; p; p = p->next) {
        if (p->table) continue;
        struct root_entry *disk = *list;
        while (disk && (!disk->table || strcmp(disk->name, p->parent))) disk = disk->next;
        if (!disk) return reject_entry(p->name, "unknown parent disk");
        bool mbr = !strcmp(disk->table, "mbr");
        if (!mbr && strcmp(disk->table, "gpt") && strcmp(disk->table, "gpt-degraded"))
            return reject_entry(p->name, "parent has no partition table");
        if (p->start >= disk->size || p->size > disk->size - p->start || (mbr && p->number > 4))
            return reject_entry(p->name, "invalid partition geometry");
        for (const struct root_entry *q = *list; q != p; q = q->next) {
            if (strcmp(q->parent, p->parent)) continue;
            if (q->number == p->number || (q->start < p->start + p->size && p->start < q->start + q->size))
                return reject_entry(p->name, "duplicate or overlapping partition");
        }
        if (mbr && !*p->uuid) continue;
        if (!valid_uuid(p->uuid, p->number, disk->table))
            return reject_entry(p->name, "missing or invalid PARTUUID");
        if (!strcasecmp(p->uuid, partuuid)) {
            if (root) ambiguous = true;
            root = p;
        }
        if (*home_uuid && !strcasecmp(p->uuid, home_uuid)) {
            if (home) ambiguous = true;
            home = p;
        }
    }
    /* Close the scan against partition publication during enumeration. */
    inventory_read_t inventory = {0};
    for (const struct root_entry *d = *list; d; d = d->next) {
        if (!d->table) continue;
        if (strcmp(attribute(d->name, "partition_table", &inventory).text, d->table) ||
            decimal(attribute(d->name, "partition_generation", &inventory).text, UINT64_MAX) != d->generation)
            return reject_entry(d->name, "partition table changed during scan");
    }
    if (ambiguous) return (struct root_device){.status = ROOT_AMBIGUOUS};
    if (!root || (*home_uuid && !home)) return (struct root_device){.status = ROOT_MISSING};
    if (home) {
        /* One parent entry supplies the GPT generation for both partitions. */
        if (home == root || strcmp(home->parent, root->parent))
            return reject_entry(home->name, "home must be a distinct partition on the root disk");
        for (const struct root_entry *d = *list; d; d = d->next)
            if (!strcmp(d->name, root->parent) && strcmp(d->table, "gpt"))
                return reject_entry(d->name, "root and home require a healthy GPT");
    }
    struct root_device result = {.status = ROOT_FOUND};
    for (const struct root_entry *d = *list; d; d = d->next)
        if (!strcmp(d->name, root->parent)) result.healthy_gpt = !strcmp(d->table, "gpt");
    snprintf(result.path, sizeof(result.path), "/dev/%s", root->name);
    if (home) snprintf(result.home_path, sizeof(result.home_path), "/dev/%s", home->name);
    return result;
}

static struct root_device read_boot_devices(const char *partuuid, const char *home_uuid, struct root_entry **list) {
    DIR *devices = opendir(BLOCK_ROOT);
    if (!devices) return (struct root_device){.status = ROOT_SCAN_ERROR, .error = errno};
    struct root_device result = scan_root(devices, partuuid, home_uuid, list);
    if (closedir(devices)) result = (struct root_device){.status = ROOT_SCAN_ERROR, .error = errno};
    return result;
}

static struct root_device find_root_device(const char *partuuid, struct root_entry **snapshot) {
    for (unsigned scan = 0; ; ++scan) {
        if (scan) usleep(100000);
        struct root_entry *list = NULL;
        struct root_device result = read_boot_devices(partuuid, "", &list);
        if (result.status == ROOT_FOUND) {
            *snapshot = list;
            return result;
        }
        free_inventory(list);
        if (result.status != ROOT_MISSING || scan + 1 == 20) return result;
    }
}

static struct root_device recheck_boot_devices(const struct root_entry *expected, const char *partuuid,
                                               const char *home_uuid) {
    struct root_entry *list = NULL;
    struct root_device result = read_boot_devices(partuuid, home_uuid, &list);
    if (result.status == ROOT_FOUND) {
        const struct root_entry *d = list;
        while (d && expected && !strcmp(d->name, expected->name) && d->table == expected->table &&
               d->generation == expected->generation && !strcmp(d->parent, expected->parent) &&
               d->number == expected->number && d->start == expected->start && d->size == expected->size &&
               !strcasecmp(d->uuid, expected->uuid)) {
            d = d->next;
            expected = expected->next;
        }
        if (d || expected) result = reject_entry(d ? d->name : expected->name, "block inventory changed");
    }
    free_inventory(list);
    return result;
}

#endif
