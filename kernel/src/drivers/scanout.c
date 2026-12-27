/*
 * SzpontOS - Staged scanout and coalesced damage
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <drivers/scanout.h>
#include <kernel/string.h>

/* Keep the extended MSC across modesets. Only the wire ABI wraps at 32 bits. */
void scanout_clock_start(scanout_clock_t *clock, uint64_t now, uint32_t khz,
                         uint32_t htotal, uint32_t vtotal, const uint32_t *counter) {
    clock->timestamp_ns = MAX(now, clock->timestamp_ns);
    clock->probe_ns = clock->candidate_ns = 0;
    clock->observations = 0;
    clock->period_ns = khz ? ((uint64_t)htotal * vtotal * 1000000 + khz / 2) / khz : 0;
    clock->hardware = counter != NULL;
    clock->counter = counter ? *counter : 0;
}

/* Return time to the next observation. A stopped firmware pipe must not
 * strand waiters. Reject discontinuities rather than importing a reset as
 * billions of frames. Software ticks advance from the last edge, not wakeup. */
uint64_t scanout_clock_sample(scanout_clock_t *clock, uint64_t now, const uint32_t *counter) {
    uint64_t period = clock->period_ns;
    if (!period || now < clock->timestamp_ns) return period;
    uint64_t elapsed = now - clock->timestamp_ns;
    if (clock->hardware && counter) {
        uint32_t delta = *counter - clock->counter;
        uint64_t expected = elapsed / period;
        /* The inherited dot clock is measured, not programmed. Allow for
         * drift over long idle intervals as well as observation jitter. */
        uint64_t tolerance = 2 + expected / 8;
        if (delta && delta <= expected + tolerance && expected <= (uint64_t)delta + tolerance) {
            clock->sequence += delta;
            clock->counter = *counter;
            clock->timestamp_ns = now;
            return 1000000;
        }
        if (!delta && elapsed < 3 * period) return 1000000;
    }
    uint64_t frames = elapsed / period;
    clock->sequence += frames;
    clock->timestamp_ns += frames * period;
    uint64_t delay = period - elapsed % period;

    /* Calls before probe_ns only advance software time. A failed probe or
     * loss of lock discards the entire candidate, never the extended MSC. */
    if (clock->hardware || now >= clock->probe_ns) {
        bool lost = clock->hardware;
        clock->hardware = false;
        clock->probe_ns = now + period;
        if (lost || !counter) {
            clock->observations = 0;
        } else {
            uint64_t span = now - clock->candidate_ns;
            uint32_t delta = *counter - clock->counter;
            if (!clock->observations || span >= 3 * period || delta > 1 + span / period) {
                clock->observations = 1;
            } else if (!delta) {
                /* Repeated reads aren't edges and don't extend the deadline. */
                return MIN(delay, clock->probe_ns - now);
            } else if (++clock->observations == 3) {
                /* The qualifying edges are already covered by software time.
                 * Only the NEXT hardware delta can advance the MSC. */
                clock->hardware = true;
                clock->timestamp_ns = now;
                clock->counter = *counter;
                return 1000000;
            }
            clock->candidate_ns = now;
            clock->counter = *counter;
        }
    }
    return clock->observations ? MIN(delay, clock->probe_ns - now) : delay;
}

int scanout_init(scanout_t *s, uint32_t *staging, uint32_t *dma, uint32_t width, uint32_t height) {
    if (!s || !staging || !dma || !width || !height || (uintptr_t)staging % 4 || (uintptr_t)dma % 4 ||
        width > UINT64_MAX / sizeof(uint32_t) / height) return -22;
    size_t bytes = (size_t)width * height * sizeof(uint32_t);
    if ((uintptr_t)staging > UINT64_MAX - bytes || (uintptr_t)dma > UINT64_MAX - bytes ||
        ((uintptr_t)staging < (uintptr_t)dma + bytes && (uintptr_t)dma < (uintptr_t)staging + bytes)) return -22;
    memset(s, 0, sizeof(*s));
    s->staging = staging;
    s->dma = dma;
    s->width = width;
    s->height = height;
    s->generation = 1;
    s->next_present = 1;
    memcpy(staging, dma, bytes);
    return 0;
}

uint64_t scanout_replace(scanout_t *s, const scanout_t *prepared) {
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    s->staging = prepared->staging;
    s->dma = prepared->dma;
    s->width = prepared->width;
    s->height = prepared->height;
    s->dirty = s->in_flight = false;
    s->in_flight_present = 0;
    s->next_present = 1;
    if (!++s->generation) ++s->generation;
    uint64_t generation = s->generation;
    spinlock_release_irqrestore(&s->lock, flags);
    return generation;
}

static bool clip(scanout_t *s, size_t x, size_t y, size_t *w, size_t *h) {
    if (!s || !s->staging || x >= s->width || y >= s->height || !*w || !*h) return false;
    *w = MIN(*w, s->width - x);
    *h = MIN(*h, s->height - y);
    return true;
}

static void damage_locked(scanout_t *s, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!s->dirty) s->damage = (scanout_rect_t){ x, y, w, h };
    else {
        uint32_t right = MAX(x + w, s->damage.x + s->damage.width);
        uint32_t bottom = MAX(y + h, s->damage.y + s->damage.height);
        s->damage.x = MIN(x, s->damage.x);
        s->damage.y = MIN(y, s->damage.y);
        s->damage.width = right - s->damage.x;
        s->damage.height = bottom - s->damage.y;
    }
    s->dirty = true;
}

bool scanout_damage(scanout_t *s, size_t x, size_t y, size_t w, size_t h) {
    if (!s) return false;
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    bool valid = clip(s, x, y, &w, &h);
    if (valid) damage_locked(s, x, y, w, h);
    spinlock_release_irqrestore(&s->lock, flags);
    return valid;
}

bool scanout_blit(scanout_t *s, const uint32_t *src, size_t pitch,
                  size_t x, size_t y, size_t w, size_t h) {
    return scanout_blit_generation(s, src, pitch, x, y, w, h, 0);
}

bool scanout_blit_generation(scanout_t *s, const uint32_t *src, size_t pitch,
                             size_t x, size_t y, size_t w, size_t h, uint64_t expected) {
    if (!src || !s) return false;
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    uint64_t generation = s->generation;
    bool valid = (!expected || (expected == generation && x < s->width && y < s->height &&
                                w <= s->width - x && h <= s->height - y)) && clip(s, x, y, &w, &h);
    spinlock_release_irqrestore(&s->lock, flags);
    if (!valid || pitch < x + w ||
        y + h - 1 > (UINT64_MAX / sizeof(uint32_t) - x - w) / pitch) return false;
    size_t extent = ((y + h - 1) * pitch + x + w) * sizeof(uint32_t);
    if ((uintptr_t)src > UINT64_MAX - extent) return false;
    for (size_t row = y; row < y + h; ++row) {
        spinlock_acquire_irqsave(&s->lock, &flags);
        if (!s->staging || generation != s->generation) {
            spinlock_release_irqrestore(&s->lock, flags);
            return false;
        }
        memmove(s->staging + row * s->width + x, src + row * pitch + x, w * sizeof(uint32_t));
        /* Publish each copied row: a consumer taking damage between rows must
         * not lose the remaining writes. No device buffer is touched here. */
        damage_locked(s, x, row, w, 1);
        spinlock_release_irqrestore(&s->lock, flags);
    }
    return true;
}

const uint32_t *scanout_freeze(scanout_t *s) {
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    const uint32_t *image = s->staging;
    s->staging = NULL;
    spinlock_release_irqrestore(&s->lock, flags);
    return image;
}

bool scanout_pending(scanout_t *s) {
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    bool pending = s->staging && s->dirty && !s->in_flight;
    spinlock_release_irqrestore(&s->lock, flags);
    return pending;
}

bool scanout_begin(scanout_t *s, scanout_rect_t *rect) {
    return scanout_begin_present(s, rect, NULL);
}

bool scanout_begin_present(scanout_t *s, scanout_rect_t *rect, uint64_t *token) {
    if (!s || !rect) return false;
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    if (!s->staging || !s->dirty || s->in_flight) {
        spinlock_release_irqrestore(&s->lock, flags);
        return false;
    }
    *rect = s->damage;
    s->dirty = false;
    s->in_flight = true;
    s->in_flight_present = (s->generation << 32) ^ s->next_present++;
    if (s->in_flight_present == 0) s->in_flight_present = (s->generation << 32) | 1;
    uint64_t present = s->in_flight_present;
    uint64_t generation = s->generation;
    spinlock_release_irqrestore(&s->lock, flags);
    for (size_t row = rect->y; row < (size_t)rect->y + rect->height; ++row) {
        spinlock_acquire_irqsave(&s->lock, &flags);
        /* A replacement can have a smaller stride and a different allocation. */
        if (!s->staging || generation != s->generation || !s->in_flight || present != s->in_flight_present) {
            spinlock_release_irqrestore(&s->lock, flags);
            return false;
        }
        size_t offset = row * s->width + rect->x;
        memcpy(s->dma + offset, s->staging + offset, (size_t)rect->width * sizeof(uint32_t));
        spinlock_release_irqrestore(&s->lock, flags);
    }
    if (token) *token = present;
    return true;
}

uint64_t scanout_generation(scanout_t *s) {
    if (!s) return 0;
    uint64_t flags, generation;
    spinlock_acquire_irqsave(&s->lock, &flags);
    generation = s->generation;
    spinlock_release_irqrestore(&s->lock, flags);
    return generation;
}

void scanout_invalidate(scanout_t *s) {
    if (!s) return;
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    ++s->generation;
    if (!s->generation) s->generation = 1;
    s->in_flight = false;
    s->in_flight_present = 0;
    s->dirty = true;
    s->damage = (scanout_rect_t){ 0, 0, s->width, s->height };
    spinlock_release_irqrestore(&s->lock, flags);
}

void scanout_present_complete(scanout_t *s, uint64_t token, scanout_present_status_t status) {
    if (!s) return;
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    if (s->in_flight && s->in_flight_present == token) {
        s->in_flight = false;
        s->in_flight_present = 0;
        if (status != SCANOUT_PRESENT_OK) {
            s->dirty = true;
            s->damage = (scanout_rect_t){ 0, 0, s->width, s->height };
        }
    }
    spinlock_release_irqrestore(&s->lock, flags);
}

void scanout_complete(scanout_t *s) {
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    s->in_flight = false;
    s->in_flight_present = 0;
    spinlock_release_irqrestore(&s->lock, flags);
}
