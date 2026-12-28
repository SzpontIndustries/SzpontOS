#ifndef SZPONTOS_FS_BCACHE_H
#define SZPONTOS_FS_BCACHE_H

#include <kernel/types.h>
#include <drivers/block.h>

#define BCACHE_MAX_BLOCK_SIZE 4096

typedef struct buffer {
    block_device_t *dev;
    uint32_t block_no;
    size_t block_size;
    bool dirty;
    bool valid;
    bool busy; /* Exclusive access from bread until brelse, including writeback. */
    uint64_t pending_flush; /* Under cache lock: write submitted, barrier outstanding. */
    wait_queue_t available;
    struct buffer *hash_next;
    struct buffer *hash_prev;
    struct buffer *lru_next;
    struct buffer *lru_prev;
    uint8_t data[BCACHE_MAX_BLOCK_SIZE];
} buffer_t;

void bcache_init(void);
buffer_t *bread(block_device_t *dev, uint32_t block_no, size_t block_size);
int bwrite(buffer_t *buf);
void brelse(buffer_t *buf);
/* Write adjacent dirty blocks, then issue the device barrier. NULL syncs all views. */
int bflush(block_device_t *dev);
int binvalidate(block_device_t *dev);

#endif /* SZPONTOS_FS_BCACHE_H */
