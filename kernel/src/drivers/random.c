/*
 * SzpontOS - CSPRNG Kernel Driver & /dev/urandom Implementation
 * Inspired by FreeBSD sys/dev/random/
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/random.h>
#include <fs/devfs.h>
#include <fs/vfs.h>
#include <drivers/rtc.h>
#include <arch/x86_64/pit.h>
#include <mm/heap.h>
#include <kernel/spinlock.h>
#include <kernel/kprint.h>
#include <kernel/string.h>

static uint32_t key[8];
static spinlock_t g_random_lock = SPINLOCK_INIT;
static bool g_random_initialized = false;

static inline uint32_t rotl(uint32_t x, unsigned k) {
    return (x << k) | (x >> (32 - k));
}

static inline uint64_t rdtsc_pure(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline void quarter(uint32_t *x, unsigned a, unsigned b, unsigned c, unsigned d) {
    x[a] += x[b]; x[d] = rotl(x[d] ^ x[a], 16);
    x[c] += x[d]; x[b] = rotl(x[b] ^ x[c], 12);
    x[a] += x[b]; x[d] = rotl(x[d] ^ x[a], 8);
    x[c] += x[d]; x[b] = rotl(x[b] ^ x[c], 7);
}

/* ChaCha20 fast key erasure: keep the first half as the next key, never
 * expose it as output. Caller holds the lock or is bootstrapping the RNG. */
static void generate(uint64_t input, void *out, size_t len) {
    uint64_t stamp = rdtsc_pure();
    uint32_t state[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574,
                          [12] = input, input >> 32, stamp, stamp >> 32};
    memcpy(state + 4, key, sizeof(key));
    uint32_t x[16];
    memcpy(x, state, sizeof(x));
    for (int round = 0; round < 10; ++round) {
        quarter(x, 0, 4, 8, 12); quarter(x, 1, 5, 9, 13);
        quarter(x, 2, 6, 10, 14); quarter(x, 3, 7, 11, 15);
        quarter(x, 0, 5, 10, 15); quarter(x, 1, 6, 11, 12);
        quarter(x, 2, 7, 8, 13); quarter(x, 3, 4, 9, 14);
    }
    for (int i = 0; i < 16; ++i) x[i] += state[i];
    memcpy(key, x, sizeof(key));
    if (len) memcpy(out, x + 8, len);
    memset(state, 0, sizeof(state));
    memset(x, 0, sizeof(x));
}

void random_add_entropy(uint64_t data) {
    spinlock_acquire(&g_random_lock);
    generate(data, NULL, 0);
    spinlock_release(&g_random_lock);
}

uint64_t random_get_u64(void) {
    uint64_t result = 0;
    random_get_bytes(&result, sizeof(result));
    return result;
}

uint32_t random_get_u32(void) {
    return (uint32_t)random_get_u64();
}

size_t random_get_bytes(void *buf, size_t len) {
    if (!g_random_initialized || !buf || len == 0)
        return 0;
    uint8_t *p = (uint8_t *)buf;
    size_t i = 0;

    while (i < len) {
        size_t n = len - i < 32 ? len - i : 32;
        spinlock_acquire(&g_random_lock);
        generate(0, p + i, n);
        spinlock_release(&g_random_lock);
        i += n;
    }

    return len;
}

/* =========================================================================
 * DevFS Device Operations for /dev/random & /dev/urandom
 * ========================================================================= */

static ssize_t dev_random_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    (void)node;
    (void)offset;
    return (ssize_t)random_get_bytes(buffer, size);
}

static ssize_t dev_random_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    (void)node;
    (void)offset;
    if (buffer && size >= 8) {
        uint64_t data;
        memcpy(&data, buffer, sizeof(data));
        random_add_entropy(data);
    }
    return (ssize_t)size;
}

static vfs_ops_t g_random_ops = {.read = dev_random_read, .write = dev_random_write};

void random_init(void) {
    if (g_random_initialized)
        return;

    generate(rtc_get_current_epoch(), NULL, 0);
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (c & (1u << 30)) {
        for (int i = 0; i < 8; ++i) {
            uint64_t word;
            unsigned char ok;
            __asm__ volatile("rdrand %0; setc %1" : "=r"(word), "=qm"(ok) :: "cc");
            if (ok) generate(word, NULL, 0);
        }
    }
    /* Include timing jitter from serializing CPU operations on virtual CPUs
     * without hardware RNG support. Mix each sample before taking the next. */
    for (int i = 0; i < 512; ++i) {
        uint64_t start = rdtsc_pure();
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
        generate(rdtsc_pure() - start, NULL, 0);
    }

    g_random_initialized = true;

    /* Register devices in /dev */
    vfs_node_t *urandom_node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    urandom_node->flags = VFS_TYPE_CHARDEVICE;
    urandom_node->permissions = 0666;
    urandom_node->ops = &g_random_ops;
    devfs_register_device("urandom", urandom_node);

    vfs_node_t *random_node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    random_node->flags = VFS_TYPE_CHARDEVICE;
    random_node->permissions = 0666;
    random_node->ops = &g_random_ops;
    devfs_register_device("random", random_node);

    klog_info("CSPRNG: /dev/urandom & /dev/random registered");
}
