#ifndef SZPONT_ROOT_DEVICE_H
#define SZPONT_ROOT_DEVICE_H

#include <dirent.h>
#include <stdlib.h>
#include "../block_identity.h"

struct root_device {
    enum { ROOT_MISSING, ROOT_FOUND, ROOT_AMBIGUOUS, ROOT_SCAN_ERROR, ROOT_INCOMPLETE } status;
    char path[sizeof("/dev/") + BLOCK_NAME_SIZE];
    const char *reason;
    int error;
};

struct root_entry {
    struct root_entry *next;
    char name[BLOCK_NAME_SIZE];
    const char *table; /* Only whole disks have a table. */
    partition_attrs_t attrs;
};

static struct root_device reject_entry(const char *name, const char *reason) {
    struct root_device result = {.status = ROOT_INCOMPLETE, .reason = reason};
    snprintf(result.path, sizeof(result.path), "/dev/%s", name);
    return result;
}

static struct root_device scan_root(DIR *devices, const char *partuuid, struct root_entry **list) {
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
        struct root_entry *d = calloc(1, sizeof(*d));
        if (!d) return (struct root_device){.status = ROOT_SCAN_ERROR, .error = ENOMEM};
        d->next = *list;
        *list = d;
        strcpy(d->name, name);
        inventory_read_t inventory = {0};
        bool partition = partition_attrs(name, &inventory, &d->attrs);
        if (inventory.failed) return reject_entry(name, "cannot read partition attributes");
        if (partition) continue;
        attribute_t table = attribute(name, "partition_table", &inventory);
        if (table.state == ABSENT) return reject_entry(name, "missing partition_table");
        if (table.state == READ_ERROR) return reject_entry(name, "cannot read partition_table");
        if (table.state == INVALID) return reject_entry(name, "invalid partition_table");
        const table_status_t *status = table_status(table.text);
        if (status->identity_error) return reject_entry(name, status->identity_error);
        d->table = status->name;
    }

    /* Resolve parents only against disks seen in this complete enumeration. */
    struct root_device result = {.status = ROOT_MISSING};
    for (struct root_entry *p = *list; p; p = p->next) {
        if (p->table) continue;
        const partition_attrs_t *a = &p->attrs;
        struct root_entry *disk = *list;
        while (disk && (!disk->table || strcmp(disk->name, a->parent.text))) disk = disk->next;
        if (!disk) return reject_entry(p->name, "unknown parent disk");
        bool mbr = !strcmp(disk->table, "mbr");
        if (!mbr && strcmp(disk->table, "gpt") && strcmp(disk->table, "gpt-degraded"))
            return reject_entry(p->name, "parent has no partition table");
        uint64_t number = decimal(a->number.text, mbr ? 4 : 8192);
        if (mbr && !number) return reject_entry(p->name, "invalid MBR partition number");
        if (mbr && a->uuid.state == ABSENT) continue;
        if (!valid_uuid(a->uuid.text, number, disk->table))
            return reject_entry(p->name, "missing or invalid PARTUUID");
        if (strcasecmp(a->uuid.text, partuuid)) continue;
        if (result.status != ROOT_MISSING) result.status = ROOT_AMBIGUOUS;
        else {
            snprintf(result.path, sizeof(result.path), "/dev/%s", p->name);
            result.status = ROOT_FOUND;
        }
    }
    return result;
}

static struct root_device find_partition_device(const char *partuuid) {
    for (unsigned scan = 0; ; ++scan) {
        if (scan) usleep(100000);
        DIR *devices = opendir(BLOCK_ROOT);
        if (!devices) return (struct root_device){.status = ROOT_SCAN_ERROR, .error = errno};
        struct root_entry *list = NULL;
        struct root_device result = scan_root(devices, partuuid, &list);
        if (closedir(devices)) result = (struct root_device){.status = ROOT_SCAN_ERROR, .error = errno};
        while (list) {
            struct root_entry *next = list->next;
            free(list);
            list = next;
        }
        if (result.status != ROOT_MISSING || scan + 1 == 20) return result;
    }
}

static inline struct root_device find_root_device(const char *partuuid) {
    return find_partition_device(partuuid);
}

#endif
