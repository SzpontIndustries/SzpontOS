#ifndef SZPONT_BLOCK_IDENTITY_H
#define SZPONT_BLOCK_IDENTITY_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef BLOCK_ROOT
#define BLOCK_ROOT "/sys/class/block"
#endif

#define BLOCK_NAME_SIZE 32

typedef enum { ABSENT, READ_ERROR, INVALID, PRESENT } state_t;
typedef struct {
    state_t state;
    char text[64];
} attribute_t;

typedef struct {
    void (*warning)(const char *);
    bool failed;
} inventory_read_t;

static attribute_t attribute(const char *name, const char *key, inventory_read_t *inventory) {
    attribute_t a = {ABSENT, {0}};
    char path[sizeof(BLOCK_ROOT) + 64];
    snprintf(path, sizeof(path), "%s/%s/%s", BLOCK_ROOT, name, key);
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0 && errno == ENOENT) return a;
    size_t len = 0;
    while (fd >= 0 && len < sizeof(a.text)) {
        ssize_t n = read(fd, a.text + len, sizeof(a.text) - len);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            close(fd);
            fd = -1;
            break;
        }
        if (!n) break;
        len += n;
    }
    if (fd < 0 || close(fd)) {
        inventory->failed = true;
        if (inventory->warning) inventory->warning(path);
        return (attribute_t){.state = READ_ERROR};
    }
    if (len == sizeof(a.text)) return (attribute_t){.state = INVALID};
    if (len && a.text[len - 1] == '\n') len--;
    if (!len) return (attribute_t){.state = INVALID};
    for (size_t i = 0; i < len; i++) {
        if (a.text[i] < ' ' || a.text[i] > '~') return (attribute_t){.state = INVALID};
    }
    a.text[len] = '\0';
    a.state = PRESENT;
    return a;
}

typedef struct {
    attribute_t parent, number, start, uuid;
} partition_attrs_t;

/* Only confirmed absence of all four markers permits whole-disk selection. */
static bool partition_attrs(const char *name, inventory_read_t *inventory, partition_attrs_t *p) {
    p->parent = attribute(name, "parent", inventory);
    p->number = attribute(name, "partition", inventory);
    p->start = attribute(name, "start", inventory);
    p->uuid = attribute(name, "partuuid", inventory);
    return p->parent.state != ABSENT || p->number.state != ABSENT ||
           p->start.state != ABSENT || p->uuid.state != ABSENT;
}

static bool block_valid_name(const char *name) {
    if (!*name || *name == '.' || strlen(name) >= BLOCK_NAME_SIZE) return false;
    for (; *name; name++) {
        char c = *name;
        if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
            !(c >= '0' && c <= '9') && !strchr("-_.", c)) return false;
    }
    return true;
}

/* Positive, canonical decimal as emitted by sysfs. */
static uint64_t decimal(const char *s, uint64_t limit) {
    uint64_t value = 0;
    if (*s == '0') return 0;
    for (; *s; s++) {
        unsigned digit = *s - '0';
        if (digit > 9 || value > limit / 10 || (value == limit / 10 && digit > limit % 10)) return 0;
        value = value * 10 + digit;
    }
    return value;
}

static bool valid_uuid(const char *s, uint64_t number, const char *table) {
    size_t len = strlen(s);
    if (len == 11) {
        if (!number || number > 4 || s[8] != '-' || s[9] != '0' || s[10] - '0' != (int)number ||
            !strcmp(table, "gpt") || !strcmp(table, "gpt-degraded")) return false;
        len = 8; /* nonzero MBR signature */
    } else if (len != 36 || !strcmp(table, "mbr")) return false;
    bool nonzero = false;
    for (size_t i = 0; i < len; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
        } else {
            if (!strchr("0123456789abcdefABCDEF", s[i])) return false;
            if (s[i] != '0') nonzero = true;
        }
    }
    return nonzero;
}

typedef struct {
    const char *name, *disk_error, *identity_error, *before_gpt_error;
} table_status_t;

/* An unrecognized disk has a scan result. Missing or invalid SysFS data does not. */
static const table_status_t *table_status(const char *value) {
#define SCAN_FAILURE(name, reason) {name, reason, "cannot establish partition identity: " reason, \
                                    "cannot establish partition identity before GPT write: " reason}
    static const table_status_t unknown = SCAN_FAILURE("unknown", "unknown partition table status");
    static const table_status_t known[] = {
        {.name = "unrecognized"}, {.name = "mbr"}, {.name = "gpt"},
        {.name = "gpt-degraded", .disk_error = "damaged GPT (gpt-degraded)"},
        {.name = "rejected", .disk_error = "invalid partition metadata (rejected)"},
        SCAN_FAILURE("io-error", "partition scan failed (io-error)"),
        SCAN_FAILURE("incomplete", "incomplete partition scan"),
        SCAN_FAILURE("stale", "stale partition table; reboot to rescan"),
    };
#undef SCAN_FAILURE
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); ++i)
        if (!strcmp(value, known[i].name)) return &known[i];
    return &unknown;
}

#ifdef __cplusplus
}
#endif
#endif
