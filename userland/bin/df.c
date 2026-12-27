#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statfs.h>

struct mount_entry {
    struct mount_entry *next;
    char *source;
    char *dir;
    size_t len;
};

static bool human, inodes;

static int read_mounts(struct mount_entry **head) {
    FILE *table = fopen("/proc/mounts", "r");
    if (!table) {
        perror("df: /proc/mounts");
        return 1;
    }

    struct mount_entry **tail = head;
    char *line = NULL;
    size_t capacity = 0;
    int status = 0;
    while (getline(&line, &capacity, table) >= 0) {
        /* SzpontOS procfs prints mount paths verbatim, including spaces.
         * Strip type, options, dump and pass from the right. */
        char *dir = strchr(line, ' ');
        if (dir) *dir++ = '\0';
        for (int i = 0; dir && i < 4; ++i) {
            char *sep = strrchr(dir, ' ');
            if (!sep) dir = NULL;
            else *sep = '\0';
        }
        if (!dir || dir[0] != '/') {
            fprintf(stderr, "df: invalid /proc/mounts entry\n");
            status = 1;
            continue;
        }
        struct mount_entry *entry = malloc(sizeof(*entry));
        if (!entry) {
            status = 1;
            break;
        }
        size_t len = strlen(dir);
        while (len > 1 && dir[len - 1] == '/') dir[--len] = '\0';
        *entry = (struct mount_entry){.source = line, .dir = dir, .len = len};
        *tail = entry;
        tail = &entry->next;
        line = NULL;
        capacity = 0;
    }
    if (ferror(table) || !feof(table) || !*head) {
        fprintf(stderr, "df: cannot read /proc/mounts\n");
        status = 1;
    }
    free(line);
    fclose(table);
    return status;
}

static const struct mount_entry *find_mount(const struct mount_entry *entry, const char *path) {
    const struct mount_entry *best = NULL;
    for (; entry; entry = entry->next) {
        size_t n = entry->len;
        if (best && n <= best->len) continue;
        if (!strncmp(path, entry->dir, n) && (n == 1 || !path[n] || path[n] == '/'))
            best = entry;
    }
    return best;
}

/* A 128-bit product has at most 39 decimal digits. */
#define COUNT_SIZE 40

static void format_count(char buf[COUNT_SIZE], uint64_t count, uint64_t unit) {
    /* Scale before narrowing: even a representable KiB count may overflow in bytes. */
    __uint128_t value = (__uint128_t)count * unit;
    if (human) {
        const char *suffix = inodes ? " KMGTPEZY" : "BKMGTPEZY";
        unsigned fraction = 0;
        while (value >= 1024 && suffix[1]) {
            fraction = ((unsigned)(value & 1023) * 10 + 512) >> 10;
            value >>= 10;
            ++suffix;
        }
        if (*suffix != ' ') {
            if (fraction == 10) {
                ++value;
                fraction = 0;
            }
            if (fraction)
                snprintf(buf, COUNT_SIZE, "%lu.%u%c", (uint64_t)value, fraction, *suffix);
            else
                snprintf(buf, COUNT_SIZE, "%lu%c", (uint64_t)value, *suffix);
            return;
        }
    } else if (!inodes) {
        value = (value + 1023) >> 10;
    }
    char digits[COUNT_SIZE];
    char *p = digits + sizeof(digits);
    *--p = '\0';
    do {
        *--p = '0' + value % 10;
        value /= 10;
    } while (value);
    strcpy(buf, p);
}

static void print_row(const char *source, const char *total, const char *used,
                      const char *avail, const char *percent, const char *dir) {
    printf("%-15s %10s %10s %10s %5s  %s\n", source, total, used, avail, percent, dir);
}

static int report(const char *operand, const struct mount_entry *mounts) {
    char resolved[PATH_MAX];
    const char *path = operand ? realpath(operand, resolved) : mounts->dir;
    struct statfs s;
    if (!path || statfs(path, &s) < 0) {
        fprintf(stderr, "df: %s: %s\n", operand ? operand : path, strerror(errno));
        return 1;
    }
    const struct mount_entry *mount = operand ? find_mount(mounts, path) : mounts;
    if (!mount) {
        fprintf(stderr, "df: %s: no matching mount\n", operand);
        return 1;
    }

    uint64_t unit = inodes ? 1 : (s.f_frsize ? s.f_frsize : s.f_bsize);
    uint64_t total = inodes ? s.f_files : s.f_blocks;
    uint64_t free_count = inodes ? s.f_ffree : s.f_bfree;
    uint64_t avail = inodes ? free_count : s.f_bavail;
    char size[COUNT_SIZE] = "-", used[COUNT_SIZE] = "-", available[COUNT_SIZE] = "-", percent[8] = "-";
    if (unit && total && total != UINT64_MAX) {
        format_count(size, total, unit);
        if (free_count <= total) {
            uint64_t taken = total - free_count;
            format_count(used, taken, unit);
            if (avail <= free_count) {
                format_count(available, avail, unit);
                uint64_t usable = taken + avail;
                if (usable) {
                    /* Round up without overflowing or needing a 128-bit division helper. */
                    unsigned pct = 0;
                    while ((__uint128_t)pct * usable < (__uint128_t)taken * 100) ++pct;
                    snprintf(percent, sizeof(percent), "%u%%", pct);
                }
            }
        }
    }
    print_row(mount->source, size, used, available, percent, mount->dir);
    return 0;
}

int main(int argc, char **argv) {
    bool options = true;
    int count = 0;
    for (int i = 1; i < argc; ++i) {
        char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) {
            argv[++count] = arg;
        } else if (!strcmp(arg, "--")) {
            options = false;
        } else if (!strcmp(arg, "--human-readable")) {
            human = true;
        } else if (!strcmp(arg, "--inodes")) {
            inodes = true;
        } else {
            for (const char *p = arg + 1; *p; ++p) {
                if (*p == 'h') human = true;
                else if (*p == 'i') inodes = true;
                else {
                    fprintf(stderr, "df: unknown option: %s\nUsage: df [-hi] [--] [FILE...]\n", arg);
                    return 1;
                }
            }
        }
    }

    struct mount_entry *mounts = NULL;
    int status = read_mounts(&mounts);
    if (!mounts) return 1;
    if (inodes)
        print_row("Filesystem", "Inodes", "IUsed", "IFree", "IUse%", "Mounted on");
    else
        print_row("Filesystem", human ? "Size" : "1K-blocks", "Used", human ? "Avail" : "Available",
                  "Use%", "Mounted on");
    for (int i = 1; i <= count; ++i) status |= report(argv[i], mounts);
    while (mounts) {
        struct mount_entry *next = mounts->next;
        if (!count) status |= report(NULL, mounts);
        free(mounts->source);
        free(mounts);
        mounts = next;
    }
    return status;
}
