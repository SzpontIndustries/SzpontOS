#include <fs/bcache.h>
#include <mm/heap.h>
#include <kernel/string.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>

#define BCACHE_ENTRIES 512
#define BCACHE_HASH_BUCKETS 256
#define BCACHE_HASH_MASK (BCACHE_HASH_BUCKETS - 1)

static buffer_t g_bcache_pool[BCACHE_ENTRIES];
static buffer_t *g_bcache_hash[BCACHE_HASH_BUCKETS];
static buffer_t *g_lru_head = NULL; /* Oldest (Least Recently Used) */
static buffer_t *g_lru_tail = NULL; /* Newest (Most Recently Used) */
static spinlock_t g_bcache_lock = SPINLOCK_INIT;
static wait_queue_t g_pool_available;

static inline uint32_t bcache_calc_hash(block_device_t *dev, uint32_t block_no) {
    uintptr_t d = (uintptr_t)dev;
    return (uint32_t)(((d >> 4) ^ block_no ^ (block_no >> 8)) & BCACHE_HASH_MASK);
}

static void lru_unlink(buffer_t *buf) {
    if (!buf)
        return;
    if (buf->lru_prev) {
        buf->lru_prev->lru_next = buf->lru_next;
    } else {
        g_lru_head = buf->lru_next;
    }
    if (buf->lru_next) {
        buf->lru_next->lru_prev = buf->lru_prev;
    } else {
        g_lru_tail = buf->lru_prev;
    }
    buf->lru_next = NULL;
    buf->lru_prev = NULL;
}

static void lru_insert_tail(buffer_t *buf) {
    if (!buf)
        return;
    buf->lru_prev = g_lru_tail;
    buf->lru_next = NULL;
    if (g_lru_tail) {
        g_lru_tail->lru_next = buf;
    } else {
        g_lru_head = buf;
    }
    g_lru_tail = buf;
}

static void lru_touch(buffer_t *buf) {
    lru_unlink(buf);
    lru_insert_tail(buf);
}

static void hash_insert(buffer_t *buf) {
    if (!buf || !buf->dev)
        return;
    uint32_t h = bcache_calc_hash(buf->dev, buf->block_no);
    buf->hash_next = g_bcache_hash[h];
    buf->hash_prev = NULL;
    if (g_bcache_hash[h]) {
        g_bcache_hash[h]->hash_prev = buf;
    }
    g_bcache_hash[h] = buf;
}

static void hash_unlink(buffer_t *buf) {
    if (!buf || !buf->dev)
        return;
    uint32_t h = bcache_calc_hash(buf->dev, buf->block_no);
    if (buf->hash_prev) {
        buf->hash_prev->hash_next = buf->hash_next;
    } else if (g_bcache_hash[h] == buf) {
        g_bcache_hash[h] = buf->hash_next;
    }
    if (buf->hash_next) {
        buf->hash_next->hash_prev = buf->hash_prev;
    }
    buf->hash_next = NULL;
    buf->hash_prev = NULL;
}

void bcache_init(void) {
    spinlock_init(&g_bcache_lock);
    wait_queue_init(&g_pool_available);
    memset(g_bcache_pool, 0, sizeof(g_bcache_pool));
    memset(g_bcache_hash, 0, sizeof(g_bcache_hash));

    g_lru_head = NULL;
    g_lru_tail = NULL;

    /* Initialize LRU list linking all entries in initial order */
    for (size_t i = 0; i < BCACHE_ENTRIES; i++) {
        buffer_t *buf = &g_bcache_pool[i];
        wait_queue_init(&buf->available);
        lru_insert_tail(buf);
    }

    klog_info("Buffer Cache initialized (%d entries, %d hash buckets, LRU eviction)", BCACHE_ENTRIES,
              BCACHE_HASH_BUCKETS);
}

/* Called with the cache lock held. Register before dropping the lock, then
 * recheck the key after waking because the slot may already have been reused. */
static void wait_for_buffer(wait_queue_t *queue) {
    wait_node_t waiter;
    wait_queue_prepare(queue, &waiter, NULL);
    spinlock_release(&g_bcache_lock);
    wait_queue_commit_timeout(queue, &waiter, 0, false);
}

/* Publish the release and drop the cache lock before waking either kind of waiter. */
static void release_locked(buffer_t *buf) {
    buf->busy = false;
    spinlock_release(&g_bcache_lock);
    wait_queue_wake_all(&buf->available);
    wait_queue_wake_all(&g_pool_available);
}

buffer_t *bread(block_device_t *dev, uint32_t block_no, size_t block_size) {
    if (!dev || !dev->sector_size || !block_size || block_size > BCACHE_MAX_BLOCK_SIZE ||
        block_size % dev->sector_size)
        return NULL;

    /* Slot indices stay stable even when concurrent users reorder the LRU. */
    uint64_t failed[(BCACHE_ENTRIES + 63) / 64] = {0};
retry:
    spinlock_acquire(&g_bcache_lock);

    /* 1. Fast O(1) hash table lookup */
    uint32_t h = bcache_calc_hash(dev, block_no);
    buffer_t *buf = g_bcache_hash[h];
    while (buf) {
        if (buf->dev == dev && buf->block_no == block_no && buf->block_size == block_size) {
            if (buf->busy) {
                wait_for_buffer(&buf->available);
                goto retry;
            }
            buf->busy = true;
            lru_touch(buf);
            spinlock_release(&g_bcache_lock);
            return buf;
        }
        buf = buf->hash_next;
    }

    /* Prefer the oldest clean slot, retaining the oldest eligible dirty fallback. */
    buffer_t *victim = NULL;
    bool all_busy = true;
    for (buf = g_lru_head; buf; buf = buf->lru_next) {
        if (buf->busy) continue;
        all_busy = false;
        if (!buf->dirty) {
            victim = buf;
            break;
        }
        size_t i = buf - g_bcache_pool;
        if (!victim && !(failed[i / 64] & (1ULL << (i % 64))))
            victim = buf;
    }

    if (all_busy) {
        wait_for_buffer(&g_pool_available);
        goto retry;
    }
    if (!victim) {
        /* Every idle slot failed writeback. Its data must remain cached. */
        spinlock_release(&g_bcache_lock);
        return NULL;
    }

    victim->busy = true;
    if (victim->dirty) {
        spinlock_release(&g_bcache_lock);
        if (bwrite(victim)) {
            size_t i = victim - g_bcache_pool;
            failed[i / 64] |= 1ULL << (i % 64);
        }
        brelse(victim);
        /* Another thread may have loaded the requested block during writeback. */
        goto retry;
    }
    hash_unlink(victim);

    /* Reserve the new key before starting the read. */
    victim->dev = dev;
    victim->block_no = block_no;
    victim->block_size = block_size;
    victim->dirty = false;
    victim->valid = false;

    hash_insert(victim);
    lru_touch(victim);
    spinlock_release(&g_bcache_lock);

    uint64_t lba = (uint64_t)block_no * (block_size / dev->sector_size);
    uint32_t count = (uint32_t)(block_size / dev->sector_size);

    if (block_read(dev, lba, count, victim->data) == 0) {
        victim->valid = true;
        return victim;
    }
    spinlock_acquire(&g_bcache_lock);
    hash_unlink(victim);
    victim->dev = NULL;
    release_locked(victim);
    return NULL;
}

int bwrite(buffer_t *buf) {
    if (!buf || !buf->busy || !buf->valid || !buf->dev)
        return -22;

    uint64_t lba = (uint64_t)buf->block_no * (buf->block_size / buf->dev->sector_size);
    uint32_t count = (uint32_t)(buf->block_size / buf->dev->sector_size);

    int res = block_writeback(buf->dev, lba, count, buf->data);
    buf->dirty = res != 0;
    return res;
}

void brelse(buffer_t *buf) {
    if (!buf)
        return;
    spinlock_acquire(&g_bcache_lock);
    release_locked(buf);
}

int bflush(block_device_t *dev) {
    int status = 0;
    for (size_t i = 0; i < BCACHE_ENTRIES; i++) {
        buffer_t *buf = &g_bcache_pool[i];
        spinlock_acquire(&g_bcache_lock);
        while (buf->busy && (!dev || buf->dev == dev)) {
            wait_for_buffer(&buf->available);
            spinlock_acquire(&g_bcache_lock);
        }
        bool write = !buf->busy && buf->valid && buf->dirty && (!dev || buf->dev == dev);
        if (write) buf->busy = true;
        spinlock_release(&g_bcache_lock);
        if (!write) continue;
        int rc = bwrite(buf);
        if (rc) {
            klog_error("bcache: writeback failed for %s block %u (%d)",
                       buf->dev ? buf->dev->name : "?", buf->block_no, rc);
            if (!status) status = rc;
        }
        brelse(buf);
    }
    for (size_t i = 0; i < block_device_get_count(); i++) {
        block_device_t *disk = block_device_get_by_index(i);
        /* Flush each physical disk once for sync, or the requested view for fsync. */
        if (dev ? disk != dev : disk->parent != NULL) continue;
        int rc = block_flush(disk);
        if (rc) {
            klog_error("bcache: device flush failed for %s (%d)", disk->name, rc);
            if (!status) status = rc;
        }
    }
    return status;
}

/* Only called with the device claimed, outside of filesystem operations. */
int binvalidate(block_device_t *dev) {
    spinlock_acquire(&g_bcache_lock);
    for (size_t i = 0; i < BCACHE_ENTRIES; ++i) {
        buffer_t *buf = &g_bcache_pool[i];
        if (buf->dev != dev) continue;
        if (buf->busy || buf->dirty) {
            spinlock_release(&g_bcache_lock);
            return -16;
        }
        hash_unlink(buf);
        buf->dev = NULL;
        buf->valid = false;
    }
    spinlock_release(&g_bcache_lock);
    return 0;
}
