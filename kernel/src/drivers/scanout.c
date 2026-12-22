/*
 * SzpontOS - Staged scanout and coalesced damage
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <drivers/scanout.h>
#include <kernel/string.h>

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
    memcpy(staging, dma, bytes);
    return 0;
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
    if (!clip(s, x, y, &w, &h)) return false;
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    damage_locked(s, x, y, w, h);
    spinlock_release_irqrestore(&s->lock, flags);
    return true;
}

bool scanout_blit(scanout_t *s, const uint32_t *src, size_t pitch,
                  size_t x, size_t y, size_t w, size_t h) {
    if (!src || !clip(s, x, y, &w, &h) || pitch < x + w ||
        y + h - 1 > (UINT64_MAX / sizeof(uint32_t) - x - w) / pitch) return false;
    size_t extent = ((y + h - 1) * pitch + x + w) * sizeof(uint32_t);
    if ((uintptr_t)src > UINT64_MAX - extent) return false;
    for (size_t row = y; row < y + h; ++row) {
        uint64_t flags;
        spinlock_acquire_irqsave(&s->lock, &flags);
        memmove(s->staging + row * s->width + x, src + row * pitch + x, w * sizeof(uint32_t));
        /* Publish each copied row: a consumer taking damage between rows must
         * not lose the remaining writes. No device buffer is touched here. */
        damage_locked(s, x, row, w, 1);
        spinlock_release_irqrestore(&s->lock, flags);
    }
    return true;
}

bool scanout_pending(scanout_t *s) {
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    bool pending = s->dirty && !s->in_flight;
    spinlock_release_irqrestore(&s->lock, flags);
    return pending;
}

bool scanout_begin(scanout_t *s, scanout_rect_t *rect) {
    if (!s || !rect) return false;
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    if (!s->dirty || s->in_flight) {
        spinlock_release_irqrestore(&s->lock, flags);
        return false;
    }
    *rect = s->damage;
    s->dirty = false;
    s->in_flight = true;
    spinlock_release_irqrestore(&s->lock, flags);
    for (size_t row = rect->y; row < (size_t)rect->y + rect->height; ++row) {
        size_t offset = row * s->width + rect->x;
        spinlock_acquire_irqsave(&s->lock, &flags);
        memcpy(s->dma + offset, s->staging + offset, (size_t)rect->width * sizeof(uint32_t));
        spinlock_release_irqrestore(&s->lock, flags);
    }
    return true;
}

void scanout_complete(scanout_t *s) {
    uint64_t flags;
    spinlock_acquire_irqsave(&s->lock, &flags);
    s->in_flight = false;
    spinlock_release_irqrestore(&s->lock, flags);
}
