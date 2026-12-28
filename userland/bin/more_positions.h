/* (C) Copyright by Szpont Industries. All rights reserved. */
#pragma once

#include <limits.h>

/* Coordinates are zero-based internally, including saved viewport anchors. */
typedef struct { off_t line, column; } position_t;
typedef struct { const char *path; position_t pos; } result_t;

enum { LIST_BYTES = 512 * 1024, LIST_COUNT = 4096 };
typedef struct {
    char bytes[LIST_BYTES + 1];
    result_t items[LIST_COUNT];
    int count, current, skipped;
} results_t;

static bool coordinate(const char *s, off_t *out) {
    long value = 0;
    for (; *s; ++s) {
        int digit = *s - '0';
        if (digit < 0 || digit > 9 || value > (LONG_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    if (!value) return false;
    *out = value - 1;
    return true;
}

static bool read_results(results_t *list, const char *name) {
    bool standard = !strcmp(name, "-");
    int fd = standard ? STDIN_FILENO : open(name, O_RDONLY | O_NOCTTY);
    if (fd < 0) { perror("more: positions0"); return false; }
    size_t size = 0;
    while (size <= LIST_BYTES) {
        ssize_t n = read(fd, list->bytes + size, sizeof list->bytes - size);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            perror("more: positions0");
            if (!standard) close(fd);
            return false;
        }
        if (!n) break;
        size += n;
    }
    if (!standard) close(fd);
    if (size > LIST_BYTES) {
        fprintf(stderr, "more: positions0 exceeds 512 KiB\n");
        return false;
    }

    const char *p = list->bytes, *end = p + size;
    for (int record = 1; p < end; ++record) {
        if (record > LIST_COUNT) {
            fprintf(stderr, "more: positions0 exceeds 4096 records\n");
            return false;
        }
        /* Consume the entire triple before validating to stay synchronized. */
        const char *fields[3];
        for (int i = 0; i < 3; ++i) {
            fields[i] = p;
            const char *nul = memchr(p, 0, end - p);
            if (!nul) {
                fprintf(stderr, "more: incomplete positions0 record %d\n", record);
                return false;
            }
            p = nul + 1;
        }
        result_t item = {.path = fields[0]};
        if (!*item.path || strlen(item.path) >= PATH_MAX ||
            !coordinate(fields[1], &item.pos.line) || !coordinate(fields[2], &item.pos.column)) {
            if (!list->skipped++) fprintf(stderr, "more: skipping invalid positions0 record %d\n", record);
            continue;
        }
        list->items[list->count++] = item;
    }
    if (!list->count) fprintf(stderr, "more: no valid positions0 results\n");
    return list->count > 0;
}
