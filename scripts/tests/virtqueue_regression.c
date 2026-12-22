/* Hosted production split-ring code; the device side accesses only the DMA
 * ring, never the driver's private descriptor bookkeeping. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <kernel/spinlock.h>
/* A hosted process cannot change the CPU interrupt flag. */
#define spinlock_acquire_irqsave(lock, flags) do { *(flags) = 0; spinlock_acquire(lock); } while (0)
#define spinlock_release_irqrestore(lock, flags) do { (void)(flags); spinlock_release(lock); } while (0)
#include "kernel/src/drivers/virtqueue.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

typedef struct {
    virtqueue_t q;
    void *ring;
    virtqueue_slot_t *slots;
    size_t bytes;
} fixture_t;

static void fixture_init(fixture_t *f, uint16_t size) {
    f->bytes = virtqueue_bytes(size);
    CHECK(f->bytes);
    f->ring = aligned_alloc(16, ALIGN_UP(f->bytes + 16, 16UL));
    f->slots = calloc(size, sizeof(*f->slots));
    CHECK(f->ring && f->slots);
    memset(f->ring, 0xa5, f->bytes + 16);
    CHECK(!virtqueue_init(&f->q, size, f->ring, 0x100000000ULL, f->bytes, f->slots));
    CHECK(f->q.desc_phys == 0x100000000ULL);
    CHECK(!(f->q.avail_phys & 1) && !(f->q.used_phys & 3));
    CHECK((uint8_t *)f->q.used + 6 + size * 8 == (uint8_t *)f->ring + f->bytes);
}

static void fixture_destroy(fixture_t *f) {
    for (unsigned i = 0; i < 16; ++i) CHECK(((uint8_t *)f->ring)[f->bytes + i] == 0xa5);
    free(f->slots);
    free(f->ring);
}

static const virtqueue_buffer_t sg[] = {
    { 0x123000, 128, false }, { 0x987000, 256, false }, { 0x246000, 64, true },
};

static void complete(virtqueue_t *q, uint32_t id, uint32_t len) {
    uint16_t index = q->used->idx;
    q->used->ring[index % q->size] = (vring_used_elem_t){ id, len };
    __atomic_store_n(&q->used->idx, (uint16_t)(index + 1), __ATOMIC_RELEASE);
}

static void geometry(void) {
    CHECK(!virtqueue_bytes(0) && !virtqueue_bytes(3) && !virtqueue_bytes(65535));
    for (uint32_t n = 1; n <= 32768; n *= 2) {
        fixture_t f;
        fixture_init(&f, n);
        CHECK(virtqueue_init(&f.q, n, f.ring, 0, f.bytes - 1, f.slots) == -22);
        CHECK(virtqueue_init(&f.q, n, (uint8_t *)f.ring + 1, 0, f.bytes, f.slots) == -22);
        CHECK(virtqueue_init(&f.q, n, f.ring, 1, f.bytes, f.slots) == -22);
        CHECK(virtqueue_init(&f.q, n, f.ring, UINT64_MAX - 15, f.bytes, f.slots) == -22);
        CHECK(virtqueue_init(&f.q, n, f.ring, 0, f.bytes, NULL) == -22);
        virtqueue_buffer_t *buffers = calloc(n, sizeof(*buffers));
        CHECK(buffers);
        for (uint32_t i = 0; i < n; ++i) buffers[i] = sg[0];
        for (unsigned retry = 0; retry < 2; ++retry) {
            uint16_t id;
            CHECK(!virtqueue_submit(&f.q, buffers, n, &f, &id));
            CHECK(f.q.num_free == 0 && f.q.num_pending == 1);
            complete(&f.q, id, 0); /* A read-only chain has no written bytes. */
            virtqueue_completion_t result;
            CHECK(virtqueue_pop(&f.q, &result) == 1 && result.cookie == &f);
            CHECK(f.q.num_free == n && !f.q.num_pending);
        }
        free(buffers);
        fixture_destroy(&f);
    }
}

static void full_and_scatter(void) {
    fixture_t f;
    fixture_init(&f, 8);
    uint16_t ids[4], spare = 0xbeef;
    virtqueue_buffer_t pair[] = { sg[0], sg[2] };
    for (unsigned i = 0; i < 4; ++i)
        CHECK(!virtqueue_submit(&f.q, pair, 2, (void *)(uintptr_t)(i + 1), &ids[i]));
    CHECK(!f.q.num_free && f.q.num_pending == 4 && f.q.avail_idx == 4);
    uint8_t before[256];
    CHECK(f.bytes <= sizeof(before));
    memcpy(before, f.ring, f.bytes);
    CHECK(virtqueue_submit(&f.q, pair, 2, NULL, &spare) == -11);
    CHECK(spare == 0xbeef && !memcmp(before, f.ring, f.bytes));
    /* The device may complete heads in the opposite order. */
    for (int i = 3; i >= 0; --i) complete(&f.q, ids[i], 64);
    for (int i = 3; i >= 0; --i) {
        virtqueue_completion_t result;
        CHECK(virtqueue_pop(&f.q, &result) == 1);
        CHECK(result.id == ids[i] && result.len == 64 && result.cookie == (void *)(uintptr_t)(i + 1));
        CHECK(f.q.num_free == (4 - i) * 2);
    }
    virtqueue_completion_t result;
    CHECK(!virtqueue_pop(&f.q, &result));
    CHECK(!virtqueue_submit(&f.q, sg, 3, &f, &spare));
    uint16_t index = spare;
    for (unsigned i = 0; i < 3; ++i) {
        vring_desc_t d = f.q.desc[index];
        CHECK(d.addr == sg[i].addr && d.len == sg[i].len);
        CHECK(d.flags == (i == 2 ? VRING_DESC_F_WRITE : VRING_DESC_F_NEXT));
        index = d.next;
    }
    complete(&f.q, spare, 24); /* Short response is returned to the consumer. */
    CHECK(virtqueue_pop(&f.q, &result) == 1 && result.cookie == &f && result.len == 24);
    CHECK(f.q.num_free == 8 && !f.q.num_pending);
    fixture_destroy(&f);
}

static void invalid_submissions(void) {
    fixture_t f;
    fixture_init(&f, 4);
    uint16_t id = 99;
    virtqueue_buffer_t bad[] = { sg[2], sg[0] };
    CHECK(virtqueue_submit(&f.q, bad, 2, NULL, &id) == -22);
    bad[0] = (virtqueue_buffer_t){ UINT64_MAX - 15, 32, false };
    CHECK(virtqueue_submit(&f.q, bad, 1, NULL, &id) == -22);
    bad[0] = (virtqueue_buffer_t){ 0, 0, true };
    CHECK(virtqueue_submit(&f.q, bad, 1, NULL, &id) == -22);
    bad[0] = bad[1] = (virtqueue_buffer_t){ 0, UINT32_MAX, true };
    CHECK(virtqueue_submit(&f.q, bad, 2, NULL, &id) == -22);
    CHECK(virtqueue_submit(&f.q, sg, 0, NULL, &id) == -22);
    CHECK(virtqueue_submit(&f.q, NULL, 1, NULL, &id) == -22);
    CHECK(virtqueue_submit(&f.q, sg, 1, NULL, NULL) == -22);
    CHECK(id == 99 && f.q.num_free == 4 && !f.q.avail->idx);
    fixture_destroy(&f);
}

static void corrupt_completions(void) {
    for (unsigned test = 0; test < 5; ++test) {
        fixture_t f;
        fixture_init(&f, 8);
        uint16_t id;
        CHECK(!virtqueue_submit(&f.q, sg, 3, &f, &id));
        uint32_t used_id = test == 0 ? 8 : test == 1 ? f.q.desc[id].next : id;
        complete(&f.q, used_id, test == 2 ? 65 : 64);
        if (test == 3) __atomic_store_n(&f.q.used->idx, 2, __ATOMIC_RELEASE);
        virtqueue_completion_t result;
        if (test == 4) {
            CHECK(virtqueue_pop(&f.q, &result) == 1);
            complete(&f.q, id, 64); /* Duplicate, not a second completion. */
        }
        uint16_t free_before = f.q.num_free;
        CHECK(virtqueue_pop(&f.q, &result) == -5 && f.q.broken);
        CHECK(f.q.num_free == free_before);
        CHECK(virtqueue_submit(&f.q, sg, 3, NULL, &id) == -5);
        CHECK(virtqueue_pop(&f.q, &result) == -5);
        fixture_destroy(&f);
    }
}

static void timeout_retains_dma(void) {
    fixture_t f;
    fixture_init(&f, 4);
    uint16_t ids[4];
    for (unsigned i = 0; i < 4; ++i) CHECK(!virtqueue_submit(&f.q, &sg[2], 1, &f, &ids[i]));
    virtqueue_break(&f.q);
    CHECK(f.q.num_free == 0 && f.q.num_pending == 4);
    complete(&f.q, ids[0], 64); /* Completion arrives after the caller timed out. */
    virtqueue_completion_t result;
    CHECK(virtqueue_pop(&f.q, &result) == -5);
    CHECK(virtqueue_submit(&f.q, sg, 1, NULL, &ids[0]) == -5);
    CHECK(f.q.num_free == 0 && f.q.num_pending == 4 && f.slots[ids[0]].active);
    /* Simulated reset acknowledgement: no further device access after here. */
    CHECK(!virtqueue_init(&f.q, 4, f.ring, 0, f.bytes, f.slots));
    CHECK(f.q.num_free == 4 && !f.q.num_pending && !f.q.broken);
    fixture_destroy(&f);
}

static void indirect_chains(void) {
    fixture_t f;
    fixture_init(&f, 2);
    _Alignas(16) vring_desc_t tables[3][130];
    virtqueue_buffer_t buffers[130];
    for (unsigned i = 0; i < 130; ++i) buffers[i] = i == 129 ? sg[2] : sg[0];
    uint16_t ids[3] = {99, 99, 99};
    memset(tables, 0xa5, sizeof(tables));
    CHECK(virtqueue_submit_indirect(&f.q, buffers, 130, tables[0], 0x100000000ULL,
                                    sizeof(tables[0]), &f, &ids[0]) == -22);
    f.q.indirect = true;
    CHECK(virtqueue_submit_indirect(&f.q, buffers, 130, tables[0], 0x100000000ULL,
                                    sizeof(tables[0]), &f, &ids[0]) == -22);
    CHECK(virtqueue_submit_indirect(&f.q, buffers, 130, tables[0], 0x100000000ULL,
                                    sizeof(tables[0]) - 1, &f, &ids[0]) == -22);
    CHECK(virtqueue_submit_indirect(&f.q, buffers, 130, tables[0], 1,
                                    sizeof(tables[0]), &f, &ids[0]) == -22);
    CHECK(virtqueue_submit_indirect(&f.q, buffers, 130, tables[0], UINT64_MAX - 15,
                                    sizeof(tables[0]), &f, &ids[0]) == -22);
    CHECK(((uint8_t *)tables)[0] == 0xa5 && !f.q.avail_idx && ids[0] == 99);
    /* Exercise indirect tables containing two descriptors on the size-2 ring. */
    for (unsigned i = 0; i < 2; ++i) {
        virtqueue_buffer_t pair[] = { sg[0], sg[2] };
        CHECK(!virtqueue_submit_indirect(&f.q, pair, 2, tables[i], 0x200000000ULL + i * 4096,
                                         sizeof(tables[i]), (void *)(uintptr_t)(i + 1), &ids[i]));
        CHECK(f.q.desc[ids[i]].flags == VRING_DESC_F_INDIRECT && f.q.desc[ids[i]].len == 2 * sizeof(vring_desc_t));
        CHECK(f.q.desc[ids[i]].addr == 0x200000000ULL + i * 4096);
        for (unsigned j = 0; j < 2; ++j) {
            CHECK(tables[i][j].addr == pair[j].addr && tables[i][j].len == pair[j].len);
            CHECK(tables[i][j].flags == (j == 1 ? VRING_DESC_F_WRITE : VRING_DESC_F_NEXT));
            CHECK(tables[i][j].next == (j == 1 ? 0 : j + 1));
        }
    }
    CHECK(f.q.num_free == 0 && f.q.num_pending == 2);
    CHECK(virtqueue_submit_indirect(&f.q, sg, 2, tables[2], 0x100000000ULL,
                                    sizeof(tables[2]), &f, &ids[2]) == -11);
    for (size_t i = 0; i < sizeof(tables[2]); ++i) CHECK(((uint8_t *)tables[2])[i] == 0xa5);
    for (int i = 1; i >= 0; --i) {
        complete(&f.q, ids[i], 64);
        virtqueue_completion_t result;
        CHECK(virtqueue_pop(&f.q, &result) == 1 && result.cookie == (void *)(uintptr_t)(i + 1));
    }
    CHECK(f.q.num_free == 2 && !f.q.num_pending);
    virtqueue_buffer_t pair[] = { sg[0], sg[2] };
    CHECK(!virtqueue_submit_indirect(&f.q, pair, 2, tables[0], 0x100000000ULL,
                                     sizeof(tables[0]), &f, &ids[0]));
    complete(&f.q, ids[0], 65);
    virtqueue_completion_t result;
    CHECK(virtqueue_pop(&f.q, &result) == -5 && f.q.num_free == 1);
    CHECK(virtqueue_submit_indirect(&f.q, pair, 2, tables[1], 0x200000000ULL,
                                    sizeof(tables[1]), &f, &ids[1]) == -5);
    fixture_destroy(&f);
}

#define REQUESTS 70000U
static void *device(void *arg) {
    virtqueue_t *q = arg;
    uint16_t avail = 0;
    for (unsigned n = 0; n < REQUESTS; ++n) {
        while (__atomic_load_n(&q->avail->idx, __ATOMIC_ACQUIRE) == avail) sched_yield();
        uint16_t id = q->avail->ring[avail % q->size];
        CHECK(id < q->size);
        uint16_t next = q->desc[id].next;
        CHECK(q->desc[id].addr == sg[0].addr && q->desc[id].flags == VRING_DESC_F_NEXT);
        CHECK(next < q->size && q->desc[next].addr == sg[2].addr && q->desc[next].flags == VRING_DESC_F_WRITE);
        complete(q, id, 64);
        ++avail;
    }
    return NULL;
}

static void wrap_and_publication(void) {
    fixture_t f;
    fixture_init(&f, 16);
    pthread_t host;
    CHECK(!pthread_create(&host, NULL, device, &f.q));
    virtqueue_buffer_t pair[] = { sg[0], sg[2] };
    unsigned submitted = 0, completed = 0;
    while (completed < REQUESTS) {
        if (submitted < REQUESTS) {
            uint16_t id;
            int rc = virtqueue_submit(&f.q, pair, 2, (void *)(uintptr_t)(submitted + 1), &id);
            CHECK(!rc || rc == -11);
            if (!rc) ++submitted;
        }
        virtqueue_completion_t result;
        int rc = virtqueue_pop(&f.q, &result);
        CHECK(rc == 0 || rc == 1);
        if (rc) {
            CHECK(result.len == 64 && result.cookie == (void *)(uintptr_t)(completed + 1));
            ++completed;
        }
    }
    CHECK(!pthread_join(host, NULL));
    CHECK(f.q.avail_idx == (uint16_t)REQUESTS && f.q.last_used_idx == (uint16_t)REQUESTS);
    CHECK(f.q.num_free == 16 && !f.q.num_pending);
    fixture_destroy(&f);
}

typedef struct {
    virtqueue_t *q;
    unsigned first;
} producer_t;

static void *producer(void *arg) {
    producer_t *p = arg;
    virtqueue_buffer_t pair[] = { sg[0], sg[2] };
    for (unsigned i = p->first; i < p->first + REQUESTS / 4; ++i) {
        uint16_t id;
        int rc;
        while ((rc = virtqueue_submit(p->q, pair, 2, (void *)(uintptr_t)(i + 1), &id)) == -11)
            sched_yield();
        CHECK(!rc);
    }
    return NULL;
}

static void multiple_producers(void) {
    fixture_t f;
    fixture_init(&f, 256);
    pthread_t host, guests[4];
    producer_t producers[4];
    bool *seen = calloc(REQUESTS, sizeof(*seen));
    CHECK(seen);
    CHECK(!pthread_create(&host, NULL, device, &f.q));
    for (unsigned i = 0; i < 4; ++i) {
        producers[i] = (producer_t){ &f.q, i * (REQUESTS / 4) };
        CHECK(!pthread_create(&guests[i], NULL, producer, &producers[i]));
    }
    for (unsigned n = 0; n < REQUESTS;) {
        virtqueue_completion_t result;
        int rc = virtqueue_pop(&f.q, &result);
        CHECK(rc == 0 || rc == 1);
        if (!rc) { sched_yield(); continue; }
        uintptr_t cookie = (uintptr_t)result.cookie;
        CHECK(cookie && cookie <= REQUESTS && !seen[cookie - 1] && result.len == 64);
        seen[cookie - 1] = true;
        ++n;
    }
    CHECK(!pthread_join(host, NULL));
    for (unsigned i = 0; i < 4; ++i) CHECK(!pthread_join(guests[i], NULL));
    CHECK(f.q.num_free == 256 && !f.q.num_pending && !f.q.broken);
    free(seen);
    fixture_destroy(&f);
}

static void *indirect_device(void *arg) {
    virtqueue_t *q = arg;
    uint16_t avail = 0;
    for (unsigned n = 0; n < REQUESTS; ++n) {
        while (__atomic_load_n(&q->avail->idx, __ATOMIC_ACQUIRE) == avail) sched_yield();
        uint16_t id = q->avail->ring[avail % q->size];
        CHECK(q->desc[id].flags == VRING_DESC_F_INDIRECT && q->desc[id].len == 130 * 16);
        const vring_desc_t *table = (const vring_desc_t *)(uintptr_t)q->desc[id].addr;
        for (unsigned i = 0; i < 130; ++i) {
            CHECK(table[i].addr == sg[i == 129 ? 2 : 0].addr);
            CHECK(table[i].flags == (i == 129 ? VRING_DESC_F_WRITE : VRING_DESC_F_NEXT));
            CHECK(table[i].next == (i == 129 ? 0 : i + 1));
        }
        complete(q, id, 64);
        ++avail;
    }
    return NULL;
}

static void indirect_publication(void) {
    fixture_t f;
    fixture_init(&f, 256);
    f.q.indirect = true;
    _Alignas(16) vring_desc_t table[130];
    virtqueue_buffer_t buffers[130];
    for (unsigned i = 0; i < 130; ++i) buffers[i] = sg[i == 129 ? 2 : 0];
    pthread_t host;
    CHECK(!pthread_create(&host, NULL, indirect_device, &f.q));
    for (unsigned n = 0; n < REQUESTS; ++n) {
        uint16_t id;
        CHECK(!virtqueue_submit_indirect(&f.q, buffers, 130, table, (uintptr_t)table, sizeof(table), &f, &id));
        virtqueue_completion_t result;
        int rc;
        while (!(rc = virtqueue_pop(&f.q, &result))) sched_yield();
        CHECK(rc == 1 && result.id == id && result.cookie == &f && f.q.num_free == 256);
    }
    CHECK(!pthread_join(host, NULL));
    CHECK(f.q.avail_idx == (uint16_t)REQUESTS && f.q.last_used_idx == (uint16_t)REQUESTS);
    fixture_destroy(&f);
}

int main(void) {
    geometry();
    invalid_submissions();
    full_and_scatter();
    corrupt_completions();
    timeout_retains_dma();
    indirect_chains();
    wrap_and_publication();
    multiple_producers();
    indirect_publication();
    puts("PASS: VirtIO split queue geometry, direct/indirect SG, full queue, invalid completions, delayed DMA, 3x70000 requests (4 producers)");
    return 0;
}
