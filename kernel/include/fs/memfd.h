#ifndef SZPONTOS_FS_MEMFD_H
#define SZPONTOS_FS_MEMFD_H

#include <fs/vfs.h>
#include <kernel/spinlock.h>
#include <kernel/types.h>

#define MFD_CLOEXEC 0x0001U
#define MFD_ALLOW_SEALING 0x0002U
#define MFD_HUGETLB 0x0004U
#define MFD_NOEXEC_SEAL 0x0008U
#define MFD_EXEC 0x0010U

#define F_ADD_SEALS 1033
#define F_GET_SEALS 1034

#define F_SEAL_SEAL 0x0001U
#define F_SEAL_SHRINK 0x0002U
#define F_SEAL_GROW 0x0004U
#define F_SEAL_WRITE 0x0008U
#define F_SEAL_FUTURE_WRITE 0x0010U
#define F_SEAL_EXEC 0x0020U

struct process;

typedef struct memfd_obj {
    spinlock_t lock;
    uint32_t refcount;
    bool allow_sealing;
    uint32_t seals;
    size_t size;
    size_t num_pages;
    size_t cap_pages;
    uintptr_t *pages;
    uint32_t writable_maps;
} memfd_obj_t;

typedef struct memfd_mapping {
    memfd_obj_t *obj;
    uintptr_t vaddr;
    size_t span;
    off_t offset;
    bool writable;
    struct memfd_mapping *next;
} memfd_mapping_t;

int memfd_create_node(const char *name, unsigned int flags, vfs_node_t **out_node);
bool memfd_is_memfd_node(const vfs_node_t *node);
int64_t memfd_fcntl(file_descriptor_t *f, int cmd, uint64_t arg);
int memfd_prepare_munmap(struct process *proc, uintptr_t vaddr, size_t span);
/* Only after all PTE removals and remote TLB acknowledgements. */
void memfd_finish_munmap(struct process *proc, uintptr_t vaddr, size_t span);
int memfd_mprotect(struct process *proc, uintptr_t vaddr, size_t span, int prot);
bool memfd_fork_clone(struct process *parent, struct process *child);
void memfd_process_exit(struct process *proc);

#endif /* SZPONTOS_FS_MEMFD_H */
