#include <fs/elf.h>
#include <drivers/random.h>
#include <mm/usercopy.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <kernel/string.h>
#include <kernel/kprint.h>

#define USER_STACK_BASE 0x00007FFFF0000000ULL
#define USER_STACK_SIZE (4 * 1024 * 1024)
#define STACK_TOP (USER_STACK_BASE + USER_STACK_SIZE)
#define STACK_LOW (STACK_TOP - ELF_INITIAL_STACK_BYTES)
_Static_assert(ELF_INITIAL_STACK_BYTES <= USER_STACK_SIZE, "initial stack exceeds reservation");
extern void arch_enter_user_mode(uintptr_t rip, uintptr_t rsp);

static void user_thread_trampoline(void) {
    thread_t *curr = sched_get_current_thread();
    if (!curr)
        return;
    arch_enter_user_mode(curr->user_entry, curr->user_stack);
}

static bool valid_header(const Elf64_Ehdr *h) {
    return !memcmp(h->e_ident, "\177ELF", 4) && h->e_ident[4] == ELFCLASS64 &&
           h->e_ident[5] == ELFDATA2LSB && h->e_ident[6] == 1 && h->e_version == 1 &&
           h->e_machine == EM_X86_64 && h->e_ehsize == sizeof(*h) &&
           (h->e_type == ET_EXEC || h->e_type == ET_DYN);
}

static int read_phdrs(vfs_node_t *file, const Elf64_Ehdr *h, Elf64_Phdr **out) {
    if (h->e_phentsize != sizeof(Elf64_Phdr) || !h->e_phnum || h->e_phoff > file->length ||
        h->e_phnum > (file->length - h->e_phoff) / sizeof(Elf64_Phdr)) return -8;
    size_t bytes = h->e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *phdrs = kmalloc(bytes);
    if (!phdrs) return -12;
    if (file->ops->read(file, h->e_phoff, bytes, phdrs) != (ssize_t)bytes) {
        kfree(phdrs);
        return -8;
    }
    *out = phdrs;
    return 0;
}

/* Map exactly the headers inspected by the caller. */
static int elf_load_segments(vfs_node_t *file, pagemap_t *map, uintptr_t base_vaddr,
                             const Elf64_Phdr *phdrs, size_t count, uintptr_t *end) {
    uintptr_t max_vaddr = 0;

    for (size_t i = 0; i < count; i++) {
        const Elf64_Phdr *p = &phdrs[i];
        if (p->p_type != PT_LOAD)
            continue;

        uintptr_t seg_vaddr = base_vaddr + p->p_vaddr;
        if (seg_vaddr < base_vaddr || !vmm_user_range(seg_vaddr, p->p_memsz) ||
            (p->p_align > 1 && ((p->p_align & (p->p_align - 1)) ||
             ((p->p_vaddr - p->p_offset) & (p->p_align - 1)))) ||
            p->p_filesz > p->p_memsz || p->p_offset > file->length ||
            p->p_filesz > file->length - p->p_offset) {
            return -1;
        }
        uintptr_t vaddr_start = ALIGN_DOWN(seg_vaddr, PAGE_SIZE);
        uintptr_t vaddr_end = ALIGN_UP(seg_vaddr + p->p_memsz, PAGE_SIZE);
        size_t page_count = (vaddr_end - vaddr_start) / PAGE_SIZE;

        if (vaddr_end > max_vaddr) {
            max_vaddr = vaddr_end;
        }

        uint64_t vmm_flags = VMM_FLAG_USER | VMM_FLAG_PRESENT;
        if (p->p_flags & PF_W)
            vmm_flags |= VMM_FLAG_WRITABLE;
        if (!(p->p_flags & PF_X))
            vmm_flags |= VMM_FLAG_NO_EXECUTE;

        for (size_t pg = 0; pg < page_count; pg++) {
            uintptr_t vpage = vaddr_start + pg * PAGE_SIZE;
            uintptr_t seg_file_start = seg_vaddr;
            uintptr_t seg_file_end = seg_vaddr + p->p_filesz;
            uintptr_t page_file_start = MAX(vpage, seg_file_start);
            uintptr_t page_file_end = MIN(vpage + PAGE_SIZE, seg_file_end);
            bool full_page_copy = (page_file_start == vpage && page_file_end == vpage + PAGE_SIZE);

            uintptr_t ppage = vmm_virt_to_phys(map, vpage);
            if (!ppage) {
                ppage = pmm_alloc_page();
                if (!ppage) {
                    klog_error("ELF: Out of physical memory while loading PT_LOAD segment!");
                    return -1;
                }
                if (!full_page_copy) {
                    memset(PHYS_TO_VIRT(ppage), 0, PAGE_SIZE);
                }
                if (!vmm_map_page(map, vpage, ppage, vmm_flags)) {
                    pmm_free_page(ppage);
                    return -1;
                }
            }

            void *kptr = PHYS_TO_VIRT(ppage);
            if (page_file_start < page_file_end) {
                size_t copy_len = page_file_end - page_file_start;
                off_t file_offset = p->p_offset + (page_file_start - seg_vaddr);
                void *dst = (void *)((uintptr_t)kptr + (page_file_start - vpage));
                if (file->ops->read(file, file_offset, copy_len, dst) != (ssize_t)copy_len) {
                    klog_error("ELF: Short read or I/O error loading PT_LOAD");
                    return -1;
                }
            }
        }
    }

    if (end) *end = max_vaddr;
    return 0;
}

int elf_load_binary_info(vfs_node_t *file, pagemap_t *map, elf_exec_info_t *info) {
    if (!file || file->flags != VFS_TYPE_FILE || !file->ops || !file->ops->read || !map || !info)
        return -8;

    memset(info, 0, sizeof(*info));

    Elf64_Ehdr ehdr;
    if (file->ops->read(file, 0, sizeof(Elf64_Ehdr), &ehdr) != sizeof(Elf64_Ehdr)) {
        klog_error("ELF: Failed to read ELF header!");
        return -8;
    }

    if (!valid_header(&ehdr)) return -8;

    uintptr_t exe_base = (ehdr.e_type == ET_DYN) ? 0x0000000000400000ULL : 0;
    Elf64_Phdr *raw_phdrs;
    int rc = read_phdrs(file, &ehdr, &raw_phdrs);
    if (rc) return rc;
    size_t phdr_size = ehdr.e_phnum * sizeof(Elf64_Phdr);
    uintptr_t phdr_vaddr = 0, declared_phdr = 0;
    bool executable_entry = false;
    for (size_t i = 0; i < ehdr.e_phnum; i++) {
        Elf64_Phdr *p = &raw_phdrs[i];
        if (p->p_type == PT_INTERP) {
            size_t path_len = p->p_filesz;
            if (info->interp_path[0] || path_len < 2 || path_len > sizeof(info->interp_path) ||
                p->p_offset > file->length || path_len > file->length - p->p_offset ||
                file->ops->read(file, p->p_offset, path_len, info->interp_path) != (ssize_t)path_len ||
                info->interp_path[0] != '/' || strnlen(info->interp_path, path_len) != path_len - 1) {
                kfree(raw_phdrs);
                return -8;
            }
        } else if (p->p_type == PT_PHDR) {
            if (declared_phdr || p->p_offset != ehdr.e_phoff || p->p_filesz < phdr_size ||
                p->p_vaddr + exe_base < exe_base) {
                kfree(raw_phdrs);
                return -8;
            }
            declared_phdr = exe_base + p->p_vaddr;
        } else if (p->p_type == PT_LOAD) {
            if ((p->p_flags & PF_X) && ehdr.e_entry >= p->p_vaddr && ehdr.e_entry - p->p_vaddr < p->p_filesz)
                executable_entry = true;
            if ((p->p_flags & PF_R) && ehdr.e_phoff >= p->p_offset && p->p_filesz >= phdr_size &&
                ehdr.e_phoff - p->p_offset <= p->p_filesz - phdr_size)
                phdr_vaddr = exe_base + p->p_vaddr + (ehdr.e_phoff - p->p_offset);
        }
    }
    if (!executable_entry || (info->interp_path[0] && (!phdr_vaddr ||
        (declared_phdr && declared_phdr != phdr_vaddr)))) {
        kfree(raw_phdrs);
        return -8;
    }
    vfs_node_t *interp_file = NULL;
    if (info->interp_path[0]) {
        interp_file = vfs_lookup(info->interp_path);
        if (!interp_file || interp_file->flags != VFS_TYPE_FILE) {
            kfree(raw_phdrs);
            return interp_file ? -13 : -2;
        }
    }
    uintptr_t calculated_brk;
    rc = elf_load_segments(file, map, exe_base, raw_phdrs, ehdr.e_phnum, &calculated_brk);
    kfree(raw_phdrs);
    if (rc) return -8;
    info->phdr_vaddr = phdr_vaddr;
    info->phnum = ehdr.e_phnum;
    info->phent = ehdr.e_phentsize;
    info->entry = exe_base + ehdr.e_entry;
    info->program_entry = info->entry;
    info->brk_start = (calculated_brk > 0x0000000000800000ULL) ? calculated_brk : 0x0000000000800000ULL;
    /* Static executables and self-relocating images own their entry point. */
    if (!interp_file) return 0;

    Elf64_Ehdr interp_ehdr;
    if (!interp_file->ops || !interp_file->ops->read ||
        interp_file->ops->read(interp_file, 0, sizeof(Elf64_Ehdr), &interp_ehdr) != sizeof(Elf64_Ehdr) ||
        !valid_header(&interp_ehdr) || interp_ehdr.e_type != ET_DYN) {
        klog_error("ELF: Failed to read interpreter header!");
        return -8;
    }
    uintptr_t interp_base = 0x0000710000000000ULL;
    if (calculated_brk > interp_base) return -8;
    Elf64_Phdr *headers;
    rc = read_phdrs(interp_file, &interp_ehdr, &headers);
    if (rc) return rc;
    size_t count = interp_ehdr.e_phnum;
    bool entry_ok = false, headers_ok = false;
    for (size_t i = 0; i < count; ++i) {
        Elf64_Phdr *p = &headers[i];
        if (p->p_type == PT_INTERP) { entry_ok = false; break; }
        if (p->p_type != PT_LOAD) continue;
        if ((p->p_flags & PF_X) && interp_ehdr.e_entry >= p->p_vaddr &&
            interp_ehdr.e_entry - p->p_vaddr < p->p_filesz) entry_ok = true;
        if ((p->p_flags & PF_R) && !p->p_offset && !p->p_vaddr &&
            p->p_filesz >= interp_ehdr.e_phoff + count * sizeof(*p)) headers_ok = true;
    }
    rc = entry_ok && headers_ok ? elf_load_segments(interp_file, map, interp_base, headers, count, NULL) : -8;
    kfree(headers);
    if (rc) return -8;
    /* For dynamic linker, AT_BASE is the interpreter's base address, and entry is interpreter entry */
    info->base_vaddr = interp_base;
    info->entry = interp_base + interp_ehdr.e_entry;
    return 0;
}

static int stack_string(pagemap_t *map, uintptr_t *sp, const char *str) {
    if (!str) return -14;
    size_t len = strnlen(str, ELF_STRING_BYTES);
    if (len == ELF_STRING_BYTES || len + 1 > *sp - STACK_LOW) return -7; /* E2BIG */
    *sp -= len + 1;
    return copy_to_user_pagemap(map, *sp, str, len + 1) ? 0 : -14;
}

/* Build in a private address space. Only publish RSP after every write succeeds. */
int elf_build_initial_stack(pagemap_t *map, elf_exec_info_t *info, const elf_startup_t *s) {
    if (!map || !info || !s || (s->argc && !s->argv) || (s->envc && !s->envp)) return -22;
    if (s->argc > ELF_MAX_ARGS || s->envc > ELF_MAX_ENVS) return -7;

    /* The rest of the 4 MiB reservation grows on demand. Never reuse ELF pages. */
    for (uintptr_t page = STACK_LOW; page < STACK_TOP; page += PAGE_SIZE) {
        if (vmm_virt_to_phys(map, page)) return -8;
        if (!vmm_alloc_user_page(map, page, 0)) return -12;
    }

    uintptr_t sp = STACK_TOP;
    int rc = stack_string(map, &sp, s->path);
    if (rc) return rc;
    uintptr_t execfn = sp;

    /* Bounded counts above include room in this buffer for both terminators. */
    uintptr_t words[ELF_MAX_ARGS + ELF_MAX_ENVS + 3];
    size_t n = 0;
    words[n++] = s->argc;
    for (size_t i = 0; i < s->argc; i++) {
        rc = stack_string(map, &sp, s->argv[i]);
        if (rc) return rc;
        words[n++] = sp;
    }
    words[n++] = 0;
    for (size_t i = 0; i < s->envc; i++) {
        rc = stack_string(map, &sp, s->envp[i]);
        if (rc) return rc;
        words[n++] = sp;
    }
    words[n++] = 0;

    uint8_t random[16];
    sp = ALIGN_DOWN(sp, 16);
    if (sp - STACK_LOW < sizeof(random)) return -7;
    sp -= sizeof(random);
    if (random_get_bytes(random, sizeof(random)) != sizeof(random)) return -5;
    if (!copy_to_user_pagemap(map, sp, random, sizeof(random))) return -14;

    const uint64_t auxv[][2] = {
        { AT_SECURE, s->uid != s->euid || s->gid != s->egid },
        { AT_HWCAP2, 0 }, { AT_HWCAP, 0 }, { AT_RANDOM, sp },
        { AT_PAGESZ, PAGE_SIZE }, { AT_CLKTCK, 100 },
        { AT_UID, s->uid }, { AT_EUID, s->euid },
        { AT_GID, s->gid }, { AT_EGID, s->egid },
        { AT_ENTRY, info->program_entry }, { AT_PHDR, info->phdr_vaddr },
        { AT_PHENT, info->phent }, { AT_PHNUM, info->phnum },
        { AT_BASE, info->base_vaddr },
        { AT_EXECFN, execfn }, { AT_NULL, 0 }
    };
    /* Alignment padding belongs above auxv, never between the vectors. */
    size_t bytes = n * sizeof(words[0]);
    if (bytes + sizeof(auxv) > sp - STACK_LOW) return -7;
    sp = ALIGN_DOWN(sp - bytes - sizeof(auxv), 16);
    if (!copy_to_user_pagemap(map, sp, words, bytes) ||
        !copy_to_user_pagemap(map, sp + bytes, auxv, sizeof(auxv))) return -14;
    info->user_stack = sp;
    return 0;
}

process_t *elf_spawn(const char *path, const char *name) {
    vfs_node_t *file = vfs_lookup(path);
    if (!file) {
        klog_error("ELF: Binary not found at '%s'", path);
        return NULL;
    }

    process_t *proc = process_create(name ? name : path);
    if (!proc) return NULL;
    elf_exec_info_t info;
    const elf_startup_t startup = {
        .path = path, .argv = &path, .argc = 1,
        .uid = proc->uid, .euid = proc->euid, .gid = proc->gid, .egid = proc->egid
    };
    if (elf_load_binary_info(file, proc->pagemap, &info) != 0 ||
        elf_build_initial_stack(proc->pagemap, &info, &startup) != 0) {
        klog_error("ELF: Failed to load binary '%s'", path);
        process_destroy_unstarted(proc);
        return NULL;
    }

    proc->brk_start = info.brk_start;
    proc->brk_current = info.brk_start;

    /* Spawn thread in process with user_thread_trampoline */
    thread_t *t = thread_create_with_context(proc, user_thread_trampoline, info.entry, info.user_stack);
    if (!t) {
        klog_error("ELF: Failed to create initial thread for '%s'", path);
        process_destroy_unstarted(proc);
        return NULL;
    }

    return proc;
}
