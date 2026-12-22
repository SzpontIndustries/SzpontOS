/*
 * SzpontOS - Anonymous Shared Memory File Subsystem (memfd_create(2) + Seals)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <fs/memfd.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/usercopy.h>
#include <mm/vmm.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <kernel/kprint.h>
#include <kernel/string.h>

#define F_SEAL_ALL_KNOWN \
    (F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_FUTURE_WRITE | F_SEAL_EXEC)

static vfs_ops_t g_memfd_ops;
static uint32_t g_memfd_next_inode = 0x4D460000U;

static void memfd_obj_unref(memfd_obj_t *obj) {
    if (!obj)
        return;
    spinlock_acquire(&obj->lock);
    if (obj->refcount > 0)
        obj->refcount--;
    bool destroy = (obj->refcount == 0);
    spinlock_release(&obj->lock);
    if (destroy) {
        if (obj->pages) {
            for (size_t i = 0; i < obj->num_pages; i++) {
                if (obj->pages[i])
                    pmm_free_page(obj->pages[i]);
            }
            kfree(obj->pages);
        }
        kfree(obj);
    }
}

/* Caller holds obj->lock. Allocates zeroed 4 KiB pages up to needed_pages. */
static bool memfd_ensure_pages_locked(memfd_obj_t *obj, size_t needed_pages) {
    if (needed_pages <= obj->num_pages)
        return true;

    if (needed_pages > obj->cap_pages) {
        size_t new_cap = obj->cap_pages ? obj->cap_pages : 4;
        while (new_cap < needed_pages) {
            if (new_cap > ((size_t)-1) / 2)
                return false;
            new_cap *= 2;
        }
        uintptr_t *new_arr = (uintptr_t *)kzalloc(new_cap * sizeof(uintptr_t));
        if (!new_arr)
            return false;
        if (obj->pages) {
            memcpy(new_arr, obj->pages, obj->num_pages * sizeof(uintptr_t));
            kfree(obj->pages);
        }
        obj->pages = new_arr;
        obj->cap_pages = new_cap;
    }

    size_t i = obj->num_pages;
    for (; i < needed_pages; i++) {
        uintptr_t phys = pmm_alloc_page();
        if (!phys) {
            while (i > obj->num_pages) {
                i--;
                pmm_free_page(obj->pages[i]);
                obj->pages[i] = 0;
            }
            return false;
        }
        memset(PHYS_TO_VIRT(phys), 0, PAGE_SIZE);
        obj->pages[i] = phys;
    }
    obj->num_pages = needed_pages;
    return true;
}

static bool copy_to_maybe_user(void *dst, const void *src, size_t len) {
    if ((uintptr_t)dst > USER_ADDR_MAX) {
        memcpy(dst, src, len);
        return true;
    }
    return copy_to_user((uintptr_t)dst, src, len);
}

static bool copy_from_maybe_user(void *dst, const void *src, size_t len) {
    if ((uintptr_t)src > USER_ADDR_MAX) {
        memcpy(dst, src, len);
        return true;
    }
    return copy_from_user(dst, (uintptr_t)src, len);
}

static ssize_t memfd_vfs_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    if (!node || !node->device_data || !buffer || offset < 0)
        return -22; /* -EINVAL */
    if (size == 0)
        return 0;

    memfd_obj_t *obj = (memfd_obj_t *)node->device_data;
    spinlock_acquire(&obj->lock);
    if ((size_t)offset >= obj->size) {
        spinlock_release(&obj->lock);
        return 0;
    }
    size_t avail = obj->size - (size_t)offset;
    size_t to_read = size < avail ? size : avail;
    size_t copied = 0;

    while (copied < to_read) {
        size_t pos = (size_t)offset + copied;
        size_t pidx = pos / PAGE_SIZE;
        size_t poff = pos % PAGE_SIZE;
        size_t chunk = PAGE_SIZE - poff;
        if (chunk > to_read - copied)
            chunk = to_read - copied;

        if (pidx < obj->num_pages && obj->pages[pidx]) {
            const uint8_t *kpage = (const uint8_t *)PHYS_TO_VIRT(obj->pages[pidx]) + poff;
            if (!copy_to_maybe_user((uint8_t *)buffer + copied, kpage, chunk)) {
                spinlock_release(&obj->lock);
                return copied > 0 ? (ssize_t)copied : -14; /* -EFAULT */
            }
        } else {
            uint8_t zeros[64];
            memset(zeros, 0, sizeof(zeros));
            size_t zrem = chunk;
            while (zrem > 0) {
                size_t z = zrem < sizeof(zeros) ? zrem : sizeof(zeros);
                if (!copy_to_maybe_user((uint8_t *)buffer + copied, zeros, z)) {
                    spinlock_release(&obj->lock);
                    return copied > 0 ? (ssize_t)copied : -14;
                }
                copied += z;
                zrem -= z;
            }
            continue;
        }
        copied += chunk;
    }

    spinlock_release(&obj->lock);
    return (ssize_t)copied;
}

static ssize_t memfd_vfs_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    if (!node || !node->device_data || !buffer || offset < 0)
        return -22; /* -EINVAL */
    if (size == 0)
        return 0;

    memfd_obj_t *obj = (memfd_obj_t *)node->device_data;
    spinlock_acquire(&obj->lock);
    if (obj->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) {
        spinlock_release(&obj->lock);
        return -1; /* -EPERM */
    }
    if ((size_t)offset > ((size_t)-1) - size) {
        spinlock_release(&obj->lock);
        return -22; /* -EINVAL */
    }

    size_t end = (size_t)offset + size;
    if (end > obj->size && (obj->seals & F_SEAL_GROW)) {
        spinlock_release(&obj->lock);
        return -1; /* -EPERM */
    }

    size_t needed_pages = ALIGN_UP(end, PAGE_SIZE) / PAGE_SIZE;
    if (!memfd_ensure_pages_locked(obj, needed_pages)) {
        spinlock_release(&obj->lock);
        return -12; /* -ENOMEM */
    }

    size_t copied = 0;
    while (copied < size) {
        size_t pos = (size_t)offset + copied;
        size_t pidx = pos / PAGE_SIZE;
        size_t poff = pos % PAGE_SIZE;
        size_t chunk = PAGE_SIZE - poff;
        if (chunk > size - copied)
            chunk = size - copied;

        uint8_t *kpage = (uint8_t *)PHYS_TO_VIRT(obj->pages[pidx]) + poff;
        if (!copy_from_maybe_user(kpage, (const uint8_t *)buffer + copied, chunk)) {
            spinlock_release(&obj->lock);
            return copied > 0 ? (ssize_t)copied : -14; /* -EFAULT */
        }
        copied += chunk;
    }

    if (end > obj->size) {
        obj->size = end;
        node->length = end;
    }
    spinlock_release(&obj->lock);
    return (ssize_t)copied;
}

static int memfd_vfs_truncate(vfs_node_t *node, off_t length) {
    if (!node || !node->device_data || length < 0)
        return -22; /* -EINVAL */

    memfd_obj_t *obj = (memfd_obj_t *)node->device_data;
    size_t new_len = (size_t)length;

    spinlock_acquire(&obj->lock);
    if (new_len < obj->size && (obj->seals & F_SEAL_SHRINK)) {
        spinlock_release(&obj->lock);
        return -1; /* -EPERM */
    }
    if (new_len > obj->size && (obj->seals & F_SEAL_GROW)) {
        spinlock_release(&obj->lock);
        return -1; /* -EPERM */
    }

    size_t needed_pages = ALIGN_UP(new_len, PAGE_SIZE) / PAGE_SIZE;
    if (needed_pages > obj->num_pages) {
        if (!memfd_ensure_pages_locked(obj, needed_pages)) {
            spinlock_release(&obj->lock);
            return -12; /* -ENOMEM */
        }
    } else if (new_len < obj->size) {
        /* Zero any shrunk tail within the boundary page and free trailing pages
         * only if no active mmap borrows them. */
        size_t last_off = new_len % PAGE_SIZE;
        if (last_off != 0 && needed_pages > 0 && needed_pages - 1 < obj->num_pages) {
            uint8_t *kpage = (uint8_t *)PHYS_TO_VIRT(obj->pages[needed_pages - 1]);
            memset(kpage + last_off, 0, PAGE_SIZE - last_off);
        }
        for (size_t p = needed_pages; p < obj->num_pages; p++) {
            if (obj->refcount <= 1) {
                if (obj->pages[p]) {
                    pmm_free_page(obj->pages[p]);
                    obj->pages[p] = 0;
                }
            } else if (obj->pages[p]) {
                memset(PHYS_TO_VIRT(obj->pages[p]), 0, PAGE_SIZE);
            }
        }
        if (obj->refcount <= 1)
            obj->num_pages = needed_pages;
    }

    obj->size = new_len;
    node->length = new_len;
    spinlock_release(&obj->lock);
    return 0;
}

static int memfd_vfs_close(vfs_node_t *node) {
    if (!node)
        return 0;
    memfd_obj_t *obj = (memfd_obj_t *)node->device_data;
    node->device_data = NULL;
    memfd_obj_unref(obj);
    kfree(node);
    return 0;
}

static uint64_t memfd_pte_flags(int prot, bool borrowed) {
    uint64_t flags = VMM_FLAG_PRESENT;
    if (prot & 7)
        flags |= VMM_FLAG_USER;
    if (prot & 2)
        flags |= VMM_FLAG_WRITABLE;
    if (!(prot & 4))
        flags |= VMM_FLAG_NO_EXECUTE;
    if (borrowed)
        flags |= VMM_FLAG_BORROWED;
    return flags;
}

static int memfd_vfs_mmap(vfs_node_t *node, void *addr, size_t length, int prot, int flags, off_t offset,
                          void **out_vaddr) {
    if (!node || !node->device_data || !out_vaddr || length == 0 || offset < 0)
        return -22; /* -EINVAL */

    process_t *proc = sched_get_current_process();
    if (!proc || !proc->pagemap)
        return -22;

    bool is_shared = ((flags & 3) == 1);
    uintptr_t vaddr = (uintptr_t)addr;
    size_t span = ALIGN_UP(length, PAGE_SIZE);
    size_t start_page = (size_t)offset / PAGE_SIZE;
    size_t num_pages = span / PAGE_SIZE;

    memfd_obj_t *obj = (memfd_obj_t *)node->device_data;
    spinlock_acquire(&obj->lock);
    if ((obj->seals & F_SEAL_EXEC) && (prot & 4)) {
        spinlock_release(&obj->lock);
        return -1; /* -EPERM */
    }
    if (is_shared && (prot & 2) && (obj->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))) {
        spinlock_release(&obj->lock);
        return -1; /* -EPERM */
    }
    if (!memfd_ensure_pages_locked(obj, start_page + num_pages)) {
        spinlock_release(&obj->lock);
        return -12; /* -ENOMEM */
    }

    memfd_mapping_t *map_rec = NULL;
    if (is_shared) {
        map_rec = (memfd_mapping_t *)kzalloc(sizeof(memfd_mapping_t));
        if (!map_rec) {
            spinlock_release(&obj->lock);
            return -12;
        }
    }

    uint64_t pflags = memfd_pte_flags(prot, is_shared);
    size_t mapped = 0;
    for (; mapped < num_pages; mapped++) {
        uintptr_t va = vaddr + mapped * PAGE_SIZE;
        uintptr_t phys = 0;
        if (is_shared) {
            phys = obj->pages[start_page + mapped];
        } else {
            phys = pmm_alloc_page();
            if (!phys) {
                spinlock_release(&obj->lock);
                for (size_t j = 0; j < mapped; j++)
                    vmm_release_user_page(proc->pagemap, vaddr + j * PAGE_SIZE);
                return -12;
            }
            memcpy(PHYS_TO_VIRT(phys), PHYS_TO_VIRT(obj->pages[start_page + mapped]), PAGE_SIZE);
        }

        /* sys_mmap already revoked the entire MAP_FIXED destination. */
        if (!vmm_map_page(proc->pagemap, va, phys, pflags)) {
            if (!is_shared)
                pmm_free_page(phys);
            spinlock_release(&obj->lock);
            for (size_t j = 0; j < mapped; j++)
                vmm_release_user_page(proc->pagemap, vaddr + j * PAGE_SIZE);
            kfree(map_rec);
            return -12;
        }
    }

    if (is_shared) {
        obj->refcount++;
        if (prot & 2)
            obj->writable_maps++;
        map_rec->obj = obj;
        map_rec->vaddr = vaddr;
        map_rec->span = span;
        map_rec->offset = offset;
        map_rec->writable = (prot & 2) != 0;
        map_rec->next = proc->memfd_mappings;
        proc->memfd_mappings = map_rec;
    }

    spinlock_release(&obj->lock);
    *out_vaddr = (void *)vaddr;
    return 0;
}

int memfd_create_node(const char *name, unsigned int flags, vfs_node_t **out_node) {
    if (!out_node)
        return -22;
    if (flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_HUGETLB | MFD_NOEXEC_SEAL | MFD_EXEC))
        return -22; /* -EINVAL */
    if (flags & MFD_HUGETLB)
        return -22; /* -EINVAL */
    if ((flags & MFD_NOEXEC_SEAL) && (flags & MFD_EXEC))
        return -22; /* -EINVAL */

    memfd_obj_t *obj = (memfd_obj_t *)kzalloc(sizeof(memfd_obj_t));
    vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!obj || !node) {
        kfree(obj);
        kfree(node);
        return -12; /* -ENOMEM */
    }

    memset(&g_memfd_ops, 0, sizeof(g_memfd_ops));
    g_memfd_ops.read = memfd_vfs_read;
    g_memfd_ops.write = memfd_vfs_write;
    g_memfd_ops.close = memfd_vfs_close;
    g_memfd_ops.truncate = memfd_vfs_truncate;
    g_memfd_ops.mmap = memfd_vfs_mmap;

    spinlock_init(&obj->lock);
    obj->refcount = 1;
    obj->allow_sealing = (flags & MFD_ALLOW_SEALING) != 0;
    obj->seals = (flags & MFD_NOEXEC_SEAL) ? F_SEAL_EXEC : 0;

    process_t *proc = sched_get_current_process();
    ksnprintf(node->name, sizeof(node->name), "memfd:%s", name ? name : "");
    node->flags = VFS_TYPE_FILE;
    node->inode = __atomic_fetch_add(&g_memfd_next_inode, 1, __ATOMIC_RELAXED);
    node->length = 0;
    node->uid = proc ? proc->euid : 0;
    node->gid = proc ? proc->egid : 0;
    node->permissions = (flags & MFD_EXEC) ? 0700 : 0600;
    node->ops = &g_memfd_ops;
    node->device_data = obj;

    *out_node = node;
    return 0;
}

bool memfd_is_memfd_node(const vfs_node_t *node) {
    return node && node->ops == &g_memfd_ops && node->device_data != NULL;
}

int64_t memfd_fcntl(file_descriptor_t *f, int cmd, uint64_t arg) {
    if (!f || !memfd_is_memfd_node(f->node))
        return -22; /* -EINVAL: seals only apply to memfd */

    memfd_obj_t *obj = (memfd_obj_t *)f->node->device_data;
    if (cmd == F_GET_SEALS) {
        spinlock_acquire(&obj->lock);
        uint32_t seals = obj->seals;
        spinlock_release(&obj->lock);
        return (int64_t)seals;
    }

    if (cmd == F_ADD_SEALS) {
        unsigned int seals = (unsigned int)arg;
        if (seals & ~F_SEAL_ALL_KNOWN)
            return -22; /* -EINVAL: unknown seal bits */
        spinlock_acquire(&obj->lock);
        if (!obj->allow_sealing || (obj->seals & F_SEAL_SEAL)) {
            spinlock_release(&obj->lock);
            return -1; /* -EPERM */
        }
        if ((seals & F_SEAL_WRITE) && !(obj->seals & F_SEAL_WRITE) && obj->writable_maps > 0) {
            spinlock_release(&obj->lock);
            return -16; /* -EBUSY: active writable shared mappings exist */
        }
        obj->seals |= seals;
        spinlock_release(&obj->lock);
        return 0;
    }

    return -22;
}

/* A middle hole needs a second owner record. Split at the right boundary
 * before touching any PTE, keeping the entire original range covered even
 * if the unmap is aborted. No allocation is allowed in the finish pass. */
int memfd_prepare_munmap(process_t *proc, uintptr_t vaddr, size_t span) {
    uintptr_t end = vaddr + span;
    for (memfd_mapping_t *m = proc->memfd_mappings; m; m = m->next) {
        if (vaddr <= m->vaddr || end >= m->vaddr + m->span)
            continue;
        memfd_mapping_t *tail = kmalloc(sizeof(*tail));
        if (!tail)
            return -12;
        *tail = *m;
        tail->vaddr = end;
        tail->span -= end - m->vaddr;
        tail->offset += (off_t)(end - m->vaddr);
        spinlock_acquire(&m->obj->lock);
        m->obj->refcount++;
        if (m->writable)
            m->obj->writable_maps++;
        spinlock_release(&m->obj->lock);
        m->span = end - m->vaddr;
        m->next = tail;
        break; /* Disjoint mappings: at most one can contain both ends. */
    }
    return 0;
}

void memfd_finish_munmap(process_t *proc, uintptr_t vaddr, size_t span) {
    uintptr_t u_end = vaddr + span;
    memfd_mapping_t **pp = &proc->memfd_mappings;
    while (*pp) {
        memfd_mapping_t *m = *pp;
        uintptr_t m_start = m->vaddr;
        uintptr_t m_end = m->vaddr + m->span;
        if (u_end <= m_start || vaddr >= m_end) {
            pp = &m->next;
            continue;
        }
        if (vaddr <= m_start && u_end >= m_end) {
            *pp = m->next;
            spinlock_acquire(&m->obj->lock);
            if (m->writable && m->obj->writable_maps > 0)
                m->obj->writable_maps--;
            spinlock_release(&m->obj->lock);
            memfd_obj_unref(m->obj);
            kfree(m);
            continue;
        }
        if (vaddr <= m_start && u_end < m_end) {
            size_t trimmed = u_end - m_start;
            m->vaddr = u_end;
            m->span -= trimmed;
            m->offset += (off_t)trimmed;
            pp = &m->next;
            continue;
        }
        if (u_end >= m_end)
            m->span = vaddr - m_start;
        pp = &m->next;
    }
}

int memfd_mprotect(process_t *proc, uintptr_t vaddr, size_t span, int prot) {
    if (!proc || span == 0)
        return 0;
    uintptr_t p_end = vaddr + span;
    for (memfd_mapping_t *m = proc->memfd_mappings; m; m = m->next) {
        uintptr_t m_end = m->vaddr + m->span;
        if (p_end <= m->vaddr || vaddr >= m_end)
            continue;
        memfd_obj_t *obj = m->obj;
        spinlock_acquire(&obj->lock);
        if ((obj->seals & F_SEAL_EXEC) && (prot & 4)) {
            spinlock_release(&obj->lock);
            return -1; /* -EPERM */
        }
        if ((obj->seals & (F_SEAL_WRITE | F_SEAL_FUTURE_WRITE)) && (prot & 2)) {
            spinlock_release(&obj->lock);
            return -1; /* -EPERM */
        }
        bool now_writable = (prot & 2) != 0;
        if (vaddr <= m->vaddr && p_end >= m_end && now_writable != m->writable) {
            if (now_writable)
                obj->writable_maps++;
            else if (obj->writable_maps > 0)
                obj->writable_maps--;
            m->writable = now_writable;
        }
        spinlock_release(&obj->lock);
    }
    return 0;
}

bool memfd_fork_clone(process_t *parent, process_t *child) {
    if (!parent || !child)
        return true;
    for (memfd_mapping_t *m = parent->memfd_mappings; m; m = m->next) {
        memfd_mapping_t *cm = (memfd_mapping_t *)kzalloc(sizeof(memfd_mapping_t));
        if (!cm)
            return false;
        cm->obj = m->obj;
        cm->vaddr = m->vaddr;
        cm->span = m->span;
        cm->offset = m->offset;
        cm->writable = m->writable;

        spinlock_acquire(&m->obj->lock);
        m->obj->refcount++;
        if (m->writable)
            m->obj->writable_maps++;

        size_t start_page = (size_t)m->offset / PAGE_SIZE;
        size_t num_pages = m->span / PAGE_SIZE;
        for (size_t i = 0; i < num_pages; i++) {
            uintptr_t va = m->vaddr + i * PAGE_SIZE;
            if (start_page + i >= m->obj->num_pages)
                break;
            uint64_t pflags = vmm_user_page_flags(parent->pagemap, va) | VMM_FLAG_BORROWED;
            vmm_release_user_page(child->pagemap, va);
            if (!vmm_map_page(child->pagemap, va, m->obj->pages[start_page + i], pflags)) {
                spinlock_release(&m->obj->lock);
                if (cm->writable && m->obj->writable_maps > 0) {
                    spinlock_acquire(&m->obj->lock);
                    m->obj->writable_maps--;
                    spinlock_release(&m->obj->lock);
                }
                memfd_obj_unref(m->obj);
                kfree(cm);
                return false;
            }
        }
        spinlock_release(&m->obj->lock);

        cm->next = child->memfd_mappings;
        child->memfd_mappings = cm;
    }
    return true;
}

void memfd_process_exit(process_t *proc) {
    if (!proc)
        return;
    while (proc->memfd_mappings) {
        memfd_mapping_t *m = proc->memfd_mappings;
        proc->memfd_mappings = m->next;
        spinlock_acquire(&m->obj->lock);
        if (m->writable && m->obj->writable_maps > 0)
            m->obj->writable_maps--;
        spinlock_release(&m->obj->lock);
        memfd_obj_unref(m->obj);
        kfree(m);
    }
}
