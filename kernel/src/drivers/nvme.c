/* SzpontOS PCI Express NVM storage
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <drivers/nvme.h>
#include <drivers/block.h>
#include <drivers/dma.h>
#include <drivers/pci.h>
#include <drivers/rtc.h>
#include <arch/x86_64/io.h>
#include <kernel/kprint.h>
#include <kernel/string.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <sched/sched.h>

enum {
    REG_CAP = 0, REG_VS = 8, REG_CC = 0x14, REG_CSTS = 0x1c,
    REG_AQA = 0x24, REG_ASQ = 0x28, REG_ACQ = 0x30, REG_DB = 0x1000,
    CC_ENABLE = 1, CSTS_READY = 1, CSTS_FATAL = 2,
    ADMIN_CREATE_SQ = 1, ADMIN_CREATE_CQ = 5, ADMIN_IDENTIFY = 6, ADMIN_SET_FEATURES = 9,
    IO_FLUSH = 0, IO_WRITE = 1, IO_READ = 2,
    QUEUE_DEPTH = 64, DATA_PAGES = 32,
};

typedef struct {
    uint8_t opcode, flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t reserved, metadata, prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
} command_t;

typedef struct {
    uint32_t result, reserved;
    uint16_t sq_head, sq_id, cid, status;
} completion_t;

_Static_assert(sizeof(command_t) == 64 && sizeof(completion_t) == 16, "NVMe queue ABI");

/* Only these pages are ever exposed to the device. In particular a timed-out
 * read cannot DMA into the filesystem's buffer after the caller returns. */
typedef struct {
    struct {
        command_t sq[PAGE_SIZE / sizeof(command_t)];
        completion_t cq[PAGE_SIZE / sizeof(completion_t)];
    } queues[2];
    uint64_t prps[PAGE_SIZE / 8];
    uint8_t data[DATA_PAGES * PAGE_SIZE];
} dma_area_t;

typedef struct {
    uint16_t head, tail, phase, cid;
} queue_t;

typedef struct nvme_controller controller_t;
typedef struct nvme_namespace {
    controller_t *ctrl;
    struct nvme_namespace *next;
    uint32_t id;
    uint8_t identifiers[24]; /* NGUID and EUI64 */
    block_device_t disk;
} namespace_t;

struct nvme_controller {
    volatile uint8_t *regs;
    dma_area_t *dma;
    uintptr_t phys;
    unsigned stride, depth, max_bytes;
    uint64_t ready_ns;
    uint8_t serial[20];
    char model[41];
    uint32_t nn;
    namespace_t *namespaces;
    queue_t queues[2];
    /* A disk's block slot serializes its aliases, but other namespaces share
     * the controller, data pages and reset domain. One command in flight. */
    bool busy, online, msix;
    wait_queue_t available, completed;
    spinlock_t irq_lock;
    int active, result;
};

#define DMA_ADDR(c, field) ((c)->phys + __builtin_offsetof(dma_area_t, field))

static bool sleepable(void) {
    return sched_is_started() && interrupts_enabled() && sched_get_current_thread();
}

static bool set_enabled(controller_t *c, bool enable) {
    /* NVM command set, 4K pages, round robin, 64/16 byte SQ/CQ entries. */
    uint32_t cc = enable ? CC_ENABLE | (6U << 16) | (4U << 20) : 0;
    mmio_write32(c->regs + REG_CC, cc);
    if ((mmio_read32(c->regs + REG_CC) & CC_ENABLE) != (cc & CC_ENABLE)) return false;
    uint64_t start = rtc_get_monotonic_ns();
    do {
        uint32_t status = mmio_read32(c->regs + REG_CSTS);
        if (status == UINT32_MAX || (enable && (status & CSTS_FATAL))) return false;
        if (!!(status & CSTS_READY) == enable) return true;
        if (sleepable()) thread_sleep(1);
        else udelay(50);
    } while (rtc_get_monotonic_ns() - start < c->ready_ns);
    return false;
}

/* Called under irq_lock from both the vector and the lost-interrupt fallback.
 * Acknowledge the CQ before EOI. A negative result is a transport failure;
 * positive NVMe status is a completed command and leaves the queue usable. */
static bool reap(controller_t *c) {
    if (c->active < 0) return false;
    unsigned id = c->active;
    queue_t *q = &c->queues[id];
    volatile completion_t *e = &c->dma->queues[id].cq[q->head];
    uint16_t status = __atomic_load_n(&e->status, __ATOMIC_ACQUIRE);
    if ((status & 1) != q->phase) return false;
    c->result = e->sq_id == id && e->cid == q->cid && e->sq_head == q->tail ? status >> 1 : -5;
    if (++q->head == c->depth) {
        q->head = 0;
        q->phase ^= 1;
    }
    mmio_write32(c->regs + REG_DB + (2 * id + 1) * c->stride, q->head);
    c->active = -1;
    return true;
}

static void nvme_irq(void *arg) {
    controller_t *c = arg;
    uint64_t flags;
    spinlock_acquire_irqsave(&c->irq_lock, &flags);
    bool done = reap(c);
    spinlock_release_irqrestore(&c->irq_lock, flags);
    if (done) wait_queue_wake_one(&c->completed);
}

static int submit(controller_t *c, unsigned id, command_t cmd) {
    queue_t *q = &c->queues[id];
    uint64_t flags, start = rtc_get_monotonic_ns();
    bool sleep = sleepable();
    spinlock_acquire_irqsave(&c->irq_lock, &flags);
    cmd.cid = ++q->cid;
    c->dma->queues[id].sq[q->tail] = cmd;
    q->tail = (q->tail + 1) % c->depth;
    c->active = id;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    mmio_write32(c->regs + REG_DB + 2 * id * c->stride, q->tail);
    spinlock_release_irqrestore(&c->irq_lock, flags);

    for (;;) {
        wait_node_t waiter;
        if (sleep) wait_queue_prepare(&c->completed, &waiter, NULL);
        spinlock_acquire_irqsave(&c->irq_lock, &flags);
        reap(c);
        uint32_t status = mmio_read32(c->regs + REG_CSTS);
        if ((status & (CSTS_READY | CSTS_FATAL)) != CSTS_READY) {
            c->result = -5;
            c->active = -1;
        } else if (c->active >= 0 && rtc_get_monotonic_ns() - start >= 30000000000ULL) {
            c->result = -110;
            c->active = -1;
        }
        bool done = c->active < 0;
        int result = c->result;
        spinlock_release_irqrestore(&c->irq_lock, flags);
        if (done) {
            if (sleep) wait_queue_cancel(&c->completed, &waiter);
            return result;
        }
        if (sleep) wait_queue_commit_timeout(&c->completed, &waiter, c->msix ? 20 : 1, true);
        else udelay(5);
    }
}

static int identify(controller_t *c, uint32_t nsid, unsigned cns) {
    memset(c->dma->data, 0, PAGE_SIZE);
    return submit(c, 0, (command_t){.opcode = ADMIN_IDENTIFY, .nsid = nsid,
                                    .prp1 = DMA_ADDR(c, data), .cdw10 = cns});
}

static bool start_queues(controller_t *c, bool recovering) {
    memset(c->dma->queues, 0, sizeof(c->dma->queues));
    for (unsigned i = 0; i < 2; i++) c->queues[i] = (queue_t){.phase = 1};
    uint32_t size = (c->depth - 1) << 16;
    mmio_write32(c->regs + REG_AQA, size | (c->depth - 1));
    *(volatile uint64_t *)(c->regs + REG_ASQ) = DMA_ADDR(c, queues[0].sq);
    *(volatile uint64_t *)(c->regs + REG_ACQ) = DMA_ADDR(c, queues[0].cq);
    if (!set_enabled(c, true) || identify(c, 0, 1)) return false;
    uint8_t *info = c->dma->data;
    uint8_t mdts = info[77];
    unsigned limit = mdts && mdts < 5 ? PAGE_SIZE << mdts : sizeof(c->dma->data);
    if (recovering && (memcmp(c->serial, info + 4, 20) || limit < c->max_bytes)) return false;
    memcpy(c->serial, info + 4, 20);
    if (!recovering) {
        c->max_bytes = limit;
        memcpy(&c->nn, info + 516, sizeof(c->nn));
        if (!c->nn) return false;
        for (unsigned i = 0; i < 40; i++) {
            uint8_t ch = info[24 + i];
            c->model[i] = ch >= 32 && ch <= 126 ? ch : ' ';
        }
        for (unsigned i = 40; i && c->model[i - 1] == ' '; i--) c->model[i - 1] = 0;
    }

    /* Request one pair (zero-based counts), then create the CQ before its SQ.
     * Both are physically contiguous and share MSI-X vector index zero. */
    return !submit(c, 0, (command_t){.opcode = ADMIN_SET_FEATURES, .cdw10 = 7}) &&
           !submit(c, 0, (command_t){.opcode = ADMIN_CREATE_CQ, .prp1 = DMA_ADDR(c, queues[1].cq),
                                     .cdw10 = size | 1, .cdw11 = c->msix ? 3 : 1}) &&
           !submit(c, 0, (command_t){.opcode = ADMIN_CREATE_SQ, .prp1 = DMA_ADDR(c, queues[1].sq),
                                     .cdw10 = size | 1, .cdw11 = (1U << 16) | 1});
}

static bool namespace_geometry(namespace_t *ns, const uint8_t *info, bool check) {
    uint64_t sectors, capacity;
    memcpy(&sectors, info, 8);
    memcpy(&capacity, info + 8, 8);
    unsigned format = (info[26] & 15) | ((info[26] >> 1) & 0x30);
    const uint8_t *lbaf = info + 128 + format * 4;
    /* No separate metadata or protection information in the block ABI. */
    if (!capacity || capacity > sectors || format > info[25] || lbaf[0] || lbaf[1] ||
        (info[29] & 7) || lbaf[2] < 9 || lbaf[2] > 12 || sectors > (uint64_t)INT64_MAX >> lbaf[2])
        return false;
    block_device_t *disk = &ns->disk;
    unsigned sector_size = 1U << lbaf[2];
    bool readonly = info[99] & 1;
    if (check) return disk->sector_count == sectors && disk->sector_size == sector_size &&
                      disk->read_only == readonly && !memcmp(ns->identifiers, info + 104, 24);
    memcpy(ns->identifiers, info + 104, 24);
    disk->read_only = readonly;
    disk->sector_count = sectors;
    disk->sector_size = sector_size;
    disk->max_sectors = ns->ctrl->max_bytes / sector_size;
    return true;
}

/* Never replay a timed-out write. Reuse DMA only after RDY clears and keep
 * published objects intact, failing closed if any namespace has changed. */
static void recover(controller_t *c) {
    c->online = false;
    if (set_enabled(c, false) && start_queues(c, true)) {
        c->online = true;
        for (namespace_t *ns = c->namespaces; ns; ns = ns->next) {
            if (identify(c, ns->id, 0) || !namespace_geometry(ns, c->dma->data, true)) {
                c->online = false;
                break;
            }
        }
    }
    if (!c->online) {
        set_enabled(c, false);
        klog_error("NVMe: controller offline after failed recovery");
    }
}

static int transfer(block_device_t *disk, uint8_t opcode, uint64_t lba, uint32_t count, void *buffer) {
    namespace_t *ns = disk->driver_data;
    controller_t *c = ns->ctrl;
    if (opcode != IO_FLUSH && (!buffer || !count || count > disk->max_sectors ||
        lba >= disk->sector_count || count > disk->sector_count - lba)) return -22;
    if (opcode == IO_WRITE && disk->read_only) return -30;
    while (__atomic_exchange_n(&c->busy, true, __ATOMIC_ACQUIRE)) {
        if (!sleepable()) return -16;
        wait_node_t waiter;
        wait_queue_prepare(&c->available, &waiter, NULL);
        if (__atomic_load_n(&c->busy, __ATOMIC_ACQUIRE))
            wait_queue_commit_timeout(&c->available, &waiter, 0, false);
        else wait_queue_cancel(&c->available, &waiter);
    }
    int rc = -5;
    if (!c->online) goto out;
    command_t cmd = {.opcode = opcode, .nsid = ns->id};
    size_t bytes = count * disk->sector_size;
    if (bytes) {
        cmd.cdw10 = (uint32_t)lba;
        cmd.cdw11 = lba >> 32;
        cmd.cdw12 = count - 1;
        cmd.prp1 = DMA_ADDR(c, data);
        if (bytes > 2 * PAGE_SIZE) cmd.prp2 = DMA_ADDR(c, prps);
        else if (bytes > PAGE_SIZE) cmd.prp2 = cmd.prp1 + PAGE_SIZE;
        if (opcode == IO_WRITE) memcpy(c->dma->data, buffer, bytes);
    }
    rc = submit(c, 1, cmd);
    if (!rc && opcode == IO_READ) memcpy(buffer, c->dma->data, bytes);
    if (rc) {
        klog_error("NVMe: %s opcode %u LBA %lu failed (%d)", disk->name, opcode, lba, rc);
        if (rc < 0) recover(c);
        else rc = -5;
    }
out:
    __atomic_store_n(&c->busy, false, __ATOMIC_RELEASE);
    wait_queue_wake_one(&c->available);
    return rc;
}

static int nvme_read(block_device_t *disk, uint64_t lba, uint32_t count, void *buffer) {
    return transfer(disk, IO_READ, lba, count, buffer);
}

static int nvme_write(block_device_t *disk, uint64_t lba, uint32_t count, const void *buffer) {
    return transfer(disk, IO_WRITE, lba, count, (void *)buffer);
}

static int nvme_flush(block_device_t *disk) {
    return transfer(disk, IO_FLUSH, 0, 0, NULL);
}

/* Stage every candidate before publishing any permanent DevFS pointers. The
 * active list is sorted and can contain holes even on a single-namespace SSD.
 * One 4K list exceeds the entire block registry's capacity. */
static bool discover(controller_t *c, unsigned index) {
    uint8_t *info = c->dma->data;
    uint32_t ids[BLOCK_MAX_DEVICES];
    unsigned count = 0;
    if (mmio_read32(c->regs + REG_VS) >= 0x10100) {
        if (identify(c, 0, 2)) return false;
        memcpy(ids, info, sizeof(ids));
        while (count < BLOCK_MAX_DEVICES && ids[count]) {
            if (ids[count] == UINT32_MAX || ids[count] > c->nn || (count && ids[count] <= ids[count - 1]))
                return false;
            count++;
        }
    } else {
        count = MIN(c->nn, BLOCK_MAX_DEVICES);
        for (unsigned i = 0; i < count; i++) ids[i] = i + 1;
    }

    namespace_t **next = &c->namespaces;
    for (unsigned i = 0; i < count; i++) {
        int rc = identify(c, ids[i], 0);
        if (rc < 0) return false;
        if (rc) {
            klog_warn("NVMe: cannot identify nvme%un%u (%d)", index, ids[i], rc);
            continue;
        }
        namespace_t *ns = kzalloc(sizeof(*ns));
        if (!ns) return false;
        ns->ctrl = c;
        ns->id = ids[i];
        if (!namespace_geometry(ns, info, false)) {
            klog_warn("NVMe: unsupported namespace geometry on nvme%un%u", index, ns->id);
            kfree(ns);
            continue;
        }
        block_device_t *disk = &ns->disk;
        ksnprintf(disk->name, sizeof(disk->name), "nvme%un%u", index, ns->id);
        memcpy(disk->model, c->model, sizeof(disk->model));
        disk->driver_data = ns;
        disk->read_blocks = nvme_read;
        disk->write_blocks = nvme_write;
        disk->flush = nvme_flush;
        *next = ns;
        next = &ns->next;
    }
    c->online = true;
    next = &c->namespaces;
    while (*next) {
        namespace_t *ns = *next;
        int rc = block_device_register(&ns->disk);
        if (rc) {
            klog_error("NVMe: cannot register %s (%d)", ns->disk.name, rc);
            *next = ns->next;
            kfree(ns);
        } else next = &ns->next;
    }
    return c->namespaces != NULL;
}

static bool probe(pci_device_t *dev, unsigned index) {
    uintptr_t base = pci_map_bar_range_uc(dev, 0, 0, PAGE_SIZE);
    if (!base) return false;
    controller_t *c = kzalloc(sizeof(*c));
    if (!c) return false;
    c->regs = (volatile uint8_t *)base;
    c->active = -1;
    spinlock_init(&c->irq_lock);
    wait_queue_init(&c->available);
    wait_queue_init(&c->completed);
    uint16_t original = pci_read16(dev->bus, dev->slot, dev->func, PCI_COMMAND);
    uint16_t command = original | PCI_COMMAND_MMIO | PCI_COMMAND_INTX_DISABLE;
    pci_write16(dev->bus, dev->slot, dev->func, PCI_COMMAND, command);
    uint64_t cap = *(volatile uint64_t *)(c->regs + REG_CAP);
    /* CSS.NVM and MPSMIN=0 are required for the command set and host pages. */
    if (!(cap & (1ULL << 37)) || ((cap >> 48) & 15) || !(cap & 0xffff)) goto fail;
    c->depth = MIN(QUEUE_DEPTH, (cap & 0xffff) + 1);
    c->stride = 4U << ((cap >> 32) & 15);
    c->ready_ns = (1 + ((cap >> 24) & 255)) * 500000000ULL;
    if (!pci_map_bar_range_uc(dev, 0, REG_DB, 3 * c->stride + 4) || !set_enabled(c, false)) goto fail;
    c->dma = dma_alloc_zero(sizeof(*c->dma), &c->phys, true);
    if (!c->dma) goto fail;
    for (unsigned i = 1; i < DATA_PAGES; i++)
        c->dma->prps[i - 1] = DMA_ADDR(c, data) + i * PAGE_SIZE;

    int vector = pci_enable_msix(dev, nvme_irq, c);
    /* Poll when routing is unavailable. Do not start queues with an already
     * owned vector or an MSI-X table whose programming failed. */
    if (vector < 0 && vector != -19 && vector != -28) {
        pmm_free_pages(c->phys, sizeof(*c->dma) / PAGE_SIZE);
        goto fail;
    }
    c->msix = vector >= 0;
    pci_write16(dev->bus, dev->slot, dev->func, PCI_COMMAND, command | PCI_COMMAND_MASTER);
    if (start_queues(c, false) && discover(c, index)) {
        klog_info("NVMe: nvme%u online (%s, %u KiB transfers)", index,
                  c->msix ? "MSI-X" : "polling", c->max_bytes / 1024);
        return true;
    }

    /* No disk was published. Detach interrupts even if reset fails. Quarantine
     * DMA pages if the device never acknowledges that it has stopped. */
    bool stopped = set_enabled(c, false);
    if (c->msix && !pci_disable_msix(dev)) stopped = false;
    if (stopped) pmm_free_pages(c->phys, sizeof(*c->dma) / PAGE_SIZE);
    else original = command & ~PCI_COMMAND_MASTER;
fail:
    pci_write16(dev->bus, dev->slot, dev->func, PCI_COMMAND, original);
    while (c->namespaces) {
        namespace_t *ns = c->namespaces;
        c->namespaces = ns->next;
        kfree(ns);
    }
    kfree(c);
    return false;
}

void nvme_init(void) {
    unsigned index = 0;
    for (pci_device_t *dev = pci_get_device_list(); dev; dev = dev->next) {
        if (dev->class_code != 1 || dev->subclass != 8 || dev->prog_if != 2) continue;
        if (!probe(dev, index++))
            klog_warn("NVMe: no usable namespaces at %02x:%02x.%u", dev->bus, dev->slot, dev->func);
    }
}
