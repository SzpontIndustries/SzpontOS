/*
 * SzpontOS - CPU staging and immutable in-flight scanout snapshots
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#ifndef SZPONTOS_DRIVERS_SCANOUT_H
#define SZPONTOS_DRIVERS_SCANOUT_H

#include <kernel/types.h>
#include <kernel/spinlock.h>

typedef struct { uint32_t x, y, width, height; } scanout_rect_t;
typedef struct {
    uint64_t sequence, timestamp_ns, period_ns;
    uint64_t probe_ns, candidate_ns;
    uint32_t counter;
    unsigned observations;
    bool hardware;
} scanout_clock_t;

void scanout_clock_start(scanout_clock_t *clock, uint64_t now, uint32_t khz,
                         uint32_t htotal, uint32_t vtotal, const uint32_t *counter);
uint64_t scanout_clock_sample(scanout_clock_t *clock, uint64_t now, const uint32_t *counter);
typedef enum {
    SCANOUT_PRESENT_OK = 0,
    SCANOUT_PRESENT_ERROR = 1,
    SCANOUT_PRESENT_INVALIDATED = 2
} scanout_present_status_t;
typedef struct {
    spinlock_t lock;
    uint32_t *staging, *dma;
    uint32_t width, height;
    scanout_rect_t damage;
    bool dirty, in_flight;
    uint64_t generation;
    uint64_t next_present;
    uint64_t in_flight_present;
} scanout_t;

/* Storage is caller-owned, tightly packed XRGB8888, disjoint, and must outlive
 * all producers and device access. Initialize only while both are stopped. */
int scanout_init(scanout_t *s, uint32_t *staging, uint32_t *dma, uint32_t width, uint32_t height);
/* Consumer owns the device queue and has fenced the first frame. */
uint64_t scanout_replace(scanout_t *s, const scanout_t *prepared);
/* Nonblocking producers: copy at most one row per irq-safe critical section.
 * src describes the whole source image with pitch pixels per row. */
bool scanout_blit(scanout_t *s, const uint32_t *src, size_t pitch,
                  size_t x, size_t y, size_t width, size_t height);
/* A nonzero generation requires an exact, unclipped update of that surface. */
bool scanout_blit_generation(scanout_t *s, const uint32_t *src, size_t pitch,
                             size_t x, size_t y, size_t width, size_t height, uint64_t expected);
/* Stop producers and return the stable CPU image without releasing DMA. */
const uint32_t *scanout_freeze(scanout_t *s);
bool scanout_damage(scanout_t *s, size_t x, size_t y, size_t width, size_t height);
bool scanout_pending(scanout_t *s);
/* One consumer. Copies only captured damage to DMA. Concurrent writes remain
 * pending for a later frame. A second begin cannot overwrite in-flight DMA. */
bool scanout_begin(scanout_t *s, scanout_rect_t *rect);
/* Begin a uniquely identified presentation. The token is invalidated when a
 * modeset replaces the scanout generation. */
bool scanout_begin_present(scanout_t *s, scanout_rect_t *rect, uint64_t *token);
uint64_t scanout_generation(scanout_t *s);
void scanout_invalidate(scanout_t *s);
void scanout_present_complete(scanout_t *s, uint64_t token, scanout_present_status_t status);
/* ONLY after completion or acknowledged reset. A timeout is not sufficient. */
void scanout_complete(scanout_t *s);

#endif
