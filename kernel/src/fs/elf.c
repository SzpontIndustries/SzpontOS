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
#define SO_BASE_START 0x0000700000000000ULL
#define MAX_LOADED_SO 64

extern void arch_enter_user_mode(uintptr_t rip, uintptr_t rsp);

static void user_thread_trampoline(void) {
    thread_t *curr = sched_get_current_thread();
    if (!curr)
        return;
    arch_enter_user_mode(curr->user_entry, curr->user_stack);
}

static void elf_write_user_mem(pagemap_t *map, uintptr_t vaddr, const void *src, size_t len) {
    if (!vmm_user_range(vaddr, len))
        return;
    size_t written = 0;
    while (written < len) {
        uintptr_t cur_vaddr = vaddr + written;
        uintptr_t page_vaddr = ALIGN_DOWN(cur_vaddr, PAGE_SIZE);
        size_t page_off = cur_vaddr - page_vaddr;
        size_t chunk = PAGE_SIZE - page_off;
        if (chunk > (len - written))
            chunk = len - written;

        uintptr_t phys = vmm_virt_to_phys(map, page_vaddr);
        if (!phys) {
            phys = pmm_alloc_page();
            if (!phys) {
                klog_error("ELF: Out of physical memory while writing user memory!");
                return;
            }
            memset(PHYS_TO_VIRT(phys), 0, PAGE_SIZE);
            vmm_map_page(map, page_vaddr, phys, VMM_FLAG_USER | VMM_FLAG_WRITABLE | VMM_FLAG_PRESENT);
        }

        uint8_t *kptr = (uint8_t *)PHYS_TO_VIRT(phys) + page_off;
        memcpy(kptr, (const uint8_t *)src + written, chunk);
        written += chunk;
    }
}

static void elf_read_user_mem(pagemap_t *map, uintptr_t vaddr, void *dst, size_t len) {
    if (!vmm_user_range(vaddr, len)) {
        memset(dst, 0, len);
        return;
    }
    size_t read_bytes = 0;
    while (read_bytes < len) {
        uintptr_t cur_vaddr = vaddr + read_bytes;
        uintptr_t page_vaddr = ALIGN_DOWN(cur_vaddr, PAGE_SIZE);
        size_t page_off = cur_vaddr - page_vaddr;
        size_t chunk = PAGE_SIZE - page_off;
        if (chunk > (len - read_bytes))
            chunk = len - read_bytes;

        uintptr_t phys = vmm_virt_to_phys(map, page_vaddr);
        if (phys) {
            uint8_t *kptr = (uint8_t *)PHYS_TO_VIRT(phys) + page_off;
            memcpy((uint8_t *)dst + read_bytes, kptr, chunk);
        } else {
            memset((uint8_t *)dst + read_bytes, 0, chunk);
        }
        read_bytes += chunk;
    }
}

static bool valid_header(const Elf64_Ehdr *h) {
    return !memcmp(h->e_ident, "\177ELF", 4) && h->e_ident[4] == ELFCLASS64 &&
           h->e_ident[5] == ELFDATA2LSB && h->e_ident[6] == 1 && h->e_version == 1 &&
           h->e_machine == EM_X86_64 && h->e_ehsize == sizeof(*h) &&
           (h->e_type == ET_EXEC || h->e_type == ET_DYN);
}

static int elf_load_segments(vfs_node_t *file, pagemap_t *map, uintptr_t base_vaddr, uintptr_t *out_memsz,
                             Elf64_Phdr **out_phdrs, size_t *out_phnum, uintptr_t *out_dyn_vaddr,
                             elf_tls_info_t *out_tls) {
    if (!file || file->flags != VFS_TYPE_FILE || !file->ops || !file->ops->read) {
        return -1;
    }

    Elf64_Ehdr ehdr;
    if (file->ops->read(file, 0, sizeof(Elf64_Ehdr), &ehdr) != sizeof(Elf64_Ehdr)) {
        return -1;
    }

    if (!valid_header(&ehdr)) {
        return -1;
    }

    if (ehdr.e_phentsize != sizeof(Elf64_Phdr) || !ehdr.e_phnum ||
        ehdr.e_phoff > file->length || ehdr.e_phnum > (file->length - ehdr.e_phoff) / sizeof(Elf64_Phdr)) return -1;
    size_t phdr_size = ehdr.e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *phdrs = (Elf64_Phdr *)kmalloc(phdr_size);
    if (!phdrs || file->ops->read(file, ehdr.e_phoff, phdr_size, phdrs) != (ssize_t)phdr_size) {
        if (phdrs)
            kfree(phdrs);
        return -1;
    }

    uintptr_t max_vaddr = 0;
    uintptr_t dyn_vaddr = 0;

    for (size_t i = 0; i < ehdr.e_phnum; i++) {
        Elf64_Phdr *p = &phdrs[i];
        if (p->p_type == PT_DYNAMIC) {
            dyn_vaddr = base_vaddr + p->p_vaddr;
        }

        if (p->p_type == PT_TLS && out_tls) {
            out_tls->image = base_vaddr + p->p_vaddr;
            out_tls->filesz = p->p_filesz;
            out_tls->memsz = p->p_memsz;
            out_tls->align = p->p_align;
        }

        if (p->p_type != PT_LOAD)
            continue;

        uintptr_t seg_vaddr = base_vaddr + p->p_vaddr;
        if (seg_vaddr < base_vaddr || !vmm_user_range(seg_vaddr, p->p_memsz) ||
            (p->p_align > 1 && ((p->p_align & (p->p_align - 1)) ||
             ((p->p_vaddr - p->p_offset) & (p->p_align - 1)))) ||
            p->p_filesz > p->p_memsz || p->p_offset > file->length ||
            p->p_filesz > file->length - p->p_offset) {
            kfree(phdrs);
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
                    kfree(phdrs);
                    return -1;
                }
                if (!full_page_copy) {
                    memset(PHYS_TO_VIRT(ppage), 0, PAGE_SIZE);
                }
                if (!vmm_map_page(map, vpage, ppage, vmm_flags)) {
                    pmm_free_page(ppage);
                    kfree(phdrs);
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
                    kfree(phdrs);
                    return -1;
                }
            }
        }
    }

    if (out_memsz)
        *out_memsz = (max_vaddr > base_vaddr) ? (max_vaddr - base_vaddr) : 0;
    if (out_phdrs)
        *out_phdrs = phdrs;
    else
        kfree(phdrs);
    if (out_phnum)
        *out_phnum = ehdr.e_phnum;
    if (out_dyn_vaddr)
        *out_dyn_vaddr = dyn_vaddr;

    return 0;
}

static int elf_parse_dynamic(pagemap_t *map, uintptr_t dyn_vaddr, uintptr_t base_vaddr, elf_loaded_so_t *so) {
    if (!dyn_vaddr)
        return 0;

    Elf64_Dyn dyn;
    uintptr_t cur = dyn_vaddr;

    uintptr_t strtab_vaddr = 0;
    size_t strsz = 0;
    uintptr_t symtab_vaddr = 0;
    size_t syment = sizeof(Elf64_Sym);
    uintptr_t hash_vaddr = 0;
    uintptr_t rela_vaddr = 0;
    size_t relasz = 0;
    uintptr_t jmprel_vaddr = 0;
    size_t pltrelsz = 0;

    while (1) {
        elf_read_user_mem(map, cur, &dyn, sizeof(Elf64_Dyn));
        if (dyn.d_tag == DT_NULL)
            break;

        switch (dyn.d_tag) {
        case DT_STRTAB:
            strtab_vaddr = base_vaddr + dyn.d_un.d_ptr;
            break;
        case DT_STRSZ:
            strsz = dyn.d_un.d_val;
            break;
        case DT_SYMTAB:
            symtab_vaddr = base_vaddr + dyn.d_un.d_ptr;
            break;
        case DT_SYMENT:
            syment = dyn.d_un.d_val ? dyn.d_un.d_val : sizeof(Elf64_Sym);
            break;
        case DT_HASH:
            hash_vaddr = base_vaddr + dyn.d_un.d_ptr;
            break;
        case DT_RELA:
            rela_vaddr = base_vaddr + dyn.d_un.d_ptr;
            break;
        case DT_RELASZ:
            relasz = dyn.d_un.d_val;
            break;
        case DT_JMPREL:
            jmprel_vaddr = base_vaddr + dyn.d_un.d_ptr;
            break;
        case DT_PLTRELSZ:
            pltrelsz = dyn.d_un.d_val;
            break;
        case DT_INIT:
            so->init_func = base_vaddr + dyn.d_un.d_ptr;
            break;
        case DT_FINI:
            so->fini_func = base_vaddr + dyn.d_un.d_ptr;
            break;
        case DT_INIT_ARRAY:
            so->init_array = base_vaddr + dyn.d_un.d_ptr;
            break;
        case DT_INIT_ARRAYSZ:
            so->init_array_sz = dyn.d_un.d_val;
            break;
        }
        cur += sizeof(Elf64_Dyn);
    }

    if (strtab_vaddr && strsz) {
        so->strtab = (char *)kmalloc(strsz);
        so->str_size = strsz;
        elf_read_user_mem(map, strtab_vaddr, so->strtab, strsz);
    }

    if (hash_vaddr) {
        uint32_t hash_hdr[2] = {0, 0};
        elf_read_user_mem(map, hash_vaddr, hash_hdr, sizeof(hash_hdr));
        if (hash_hdr[0] > 0 && hash_hdr[1] > 0) {
            so->nbucket = hash_hdr[0];
            so->nchain = hash_hdr[1];
            size_t hash_words = 2 + so->nbucket + so->nchain;
            so->hashtab = (uint32_t *)kmalloc(hash_words * sizeof(uint32_t));
            if (so->hashtab) {
                elf_read_user_mem(map, hash_vaddr, so->hashtab, hash_words * sizeof(uint32_t));
                so->buckets = &so->hashtab[2];
                so->chains = &so->hashtab[2 + so->nbucket];
            }
        }
    }

    if (symtab_vaddr && syment) {
        size_t exact_syms = so->nchain;
        if (exact_syms == 0) {
            exact_syms = (strtab_vaddr > symtab_vaddr) ? (strtab_vaddr - symtab_vaddr) / syment : 2048;
        }
        if (exact_syms > 0) {
            so->symtab = (Elf64_Sym *)kmalloc(exact_syms * sizeof(Elf64_Sym));
            so->sym_count = exact_syms;
            elf_read_user_mem(map, symtab_vaddr, so->symtab, exact_syms * sizeof(Elf64_Sym));
        }
    }

    if (rela_vaddr && relasz) {
        so->rela_count = relasz / sizeof(Elf64_Rela);
        so->rela = (Elf64_Rela *)kmalloc(relasz);
        elf_read_user_mem(map, rela_vaddr, so->rela, relasz);
    }

    if (jmprel_vaddr && pltrelsz) {
        so->jmprel_count = pltrelsz / sizeof(Elf64_Rela);
        so->jmprel = (Elf64_Rela *)kmalloc(pltrelsz);
        elf_read_user_mem(map, jmprel_vaddr, so->jmprel, pltrelsz);
    }

    return 0;
}

static inline uint32_t elf_hash(const char *name) {
    uint32_t h = 0, g;
    while (*name) {
        h = (h << 4) + (uint8_t)*name++;
        if ((g = h & 0xf0000000))
            h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

static Elf64_Sym *elf_find_symbol_in_so(elf_loaded_so_t *so, const char *name, uint32_t h) {
    if (!so || !so->symtab || !so->strtab)
        return NULL;

    if (so->hashtab && so->nbucket > 0) {
        uint32_t sym_idx = so->buckets[h % so->nbucket];
        while (sym_idx != 0 && sym_idx < so->sym_count) {
            Elf64_Sym *sym = &so->symtab[sym_idx];
            if (sym->st_name < so->str_size) {
                const char *sym_name = so->strtab + sym->st_name;
                if (strcmp(sym_name, name) == 0 && sym->st_shndx != 0) {
                    return sym;
                }
            }
            sym_idx = so->chains[sym_idx];
        }
        return NULL;
    }

    for (size_t s = 0; s < so->sym_count; s++) {
        Elf64_Sym *sym = &so->symtab[s];
        if (sym->st_name < so->str_size) {
            const char *sym_name = so->strtab + sym->st_name;
            if (strcmp(sym_name, name) == 0 && sym->st_shndx != 0) {
                return sym;
            }
        }
    }
    return NULL;
}

static uintptr_t elf_lookup_symbol_in_so(elf_loaded_so_t *so, const char *name, uint32_t h, size_t *out_size) {
    Elf64_Sym *sym = elf_find_symbol_in_so(so, name, h);
    if (!sym)
        return 0;
    if (out_size)
        *out_size = sym->st_size;
    return so->base_vaddr + sym->st_value;
}

static uintptr_t elf_resolve_symbol_ext(const char *name, elf_loaded_so_t *so_list, size_t so_count, size_t *out_size) {
    if (!name || !*name)
        return 0;

    uint32_t h = elf_hash(name);
    for (size_t i = 0; i < so_count; i++) {
        uintptr_t addr = elf_lookup_symbol_in_so(&so_list[i], name, h, out_size);
        if (addr != 0)
            return addr;
    }
    return 0;
}

static uintptr_t elf_resolve_symbol(const char *name, elf_loaded_so_t *so_list, size_t so_count) {
    return elf_resolve_symbol_ext(name, so_list, so_count, NULL);
}

static inline void elf_write_u64_cached(pagemap_t *map, uintptr_t vaddr, uint64_t val, uintptr_t *last_vpage, uint8_t **last_kptr) {
    if (!vmm_user_range(vaddr, sizeof(val)))
        return;
    uintptr_t page_vaddr = ALIGN_DOWN(vaddr, PAGE_SIZE);
    size_t page_off = vaddr - page_vaddr;
    if (page_off + sizeof(uint64_t) <= PAGE_SIZE) {
        if (page_vaddr != *last_vpage || !*last_kptr) {
            uintptr_t phys = vmm_virt_to_phys(map, page_vaddr);
            if (!phys) {
                phys = pmm_alloc_page();
                if (!phys) {
                    klog_error("ELF: Out of physical memory while applying relocations!");
                    return;
                }
                memset(PHYS_TO_VIRT(phys), 0, PAGE_SIZE);
                vmm_map_page(map, page_vaddr, phys, VMM_FLAG_USER | VMM_FLAG_WRITABLE | VMM_FLAG_PRESENT);
            }
            *last_vpage = page_vaddr;
            *last_kptr = (uint8_t *)PHYS_TO_VIRT(phys);
        }
        *(uint64_t *)(*last_kptr + page_off) = val;
    } else {
        elf_write_user_mem(map, vaddr, &val, sizeof(uint64_t));
    }
}

static int elf_apply_relocations(pagemap_t *map, elf_loaded_so_t *target, elf_loaded_so_t *so_list, size_t so_count) {
    if (!target)
        return -1;

    size_t target_idx = (size_t)(target - so_list) + 1;
    uintptr_t last_vpage = 0;
    uint8_t *last_kptr = NULL;

    /* Process .rela.dyn */
    if (target->rela && target->rela_count) {
        for (size_t i = 0; i < target->rela_count; i++) {
            Elf64_Rela *rel = &target->rela[i];
            uint32_t type = ELF64_R_TYPE(rel->r_info);
            uint32_t sym_idx = ELF64_R_SYM(rel->r_info);
            uintptr_t dest_vaddr = target->base_vaddr + rel->r_offset;

            if (type == R_X86_64_RELATIVE) {
                uint64_t val = target->base_vaddr + rel->r_addend;
                elf_write_u64_cached(map, dest_vaddr, val, &last_vpage, &last_kptr);
                continue;
            }

            if (type == R_X86_64_NONE)
                continue;

            uintptr_t sym_val = 0;
            size_t sym_size = 0;
            if (sym_idx != 0 && target->symtab && sym_idx < target->sym_count) {
                Elf64_Sym *sym = &target->symtab[sym_idx];
                if (sym->st_name < target->str_size) {
                    const char *sym_name = target->strtab + sym->st_name;
                    if (type == R_X86_64_COPY) {
                        sym_val = elf_resolve_symbol_ext(sym_name, so_list + 1, so_count > 1 ? so_count - 1 : 0, &sym_size);
                    } else {
                        sym_val = elf_resolve_symbol_ext(sym_name, so_list, so_count, &sym_size);
                    }
                    if (!sym_val && sym->st_shndx != 0) {
                        sym_val = target->base_vaddr + sym->st_value;
                        sym_size = sym->st_size;
                    }
                }
            }

            uint64_t val = 0;
            switch (type) {
            case R_X86_64_GLOB_DAT:
            case R_X86_64_JUMP_SLOT:
                val = sym_val;
                elf_write_u64_cached(map, dest_vaddr, val, &last_vpage, &last_kptr);
                break;
            case R_X86_64_64:
                val = sym_val + rel->r_addend;
                elf_write_u64_cached(map, dest_vaddr, val, &last_vpage, &last_kptr);
                break;
            case R_X86_64_32:
            case R_X86_64_32S: {
                uint32_t val32 = (uint32_t)(sym_val + rel->r_addend);
                elf_write_user_mem(map, dest_vaddr, &val32, sizeof(uint32_t));
                break;
            }
            case R_X86_64_DTPMOD64: {
                uint64_t mod_id = target_idx;
                if (sym_idx != 0 && target->symtab && sym_idx < target->sym_count) {
                    Elf64_Sym *sym = &target->symtab[sym_idx];
                    if (sym->st_shndx != 0) {
                        mod_id = target_idx;
                    } else if (sym->st_name < target->str_size) {
                        const char *sym_name = target->strtab + sym->st_name;
                        uint32_t h = elf_hash(sym_name);
                        for (size_t s = 0; s < so_count; s++) {
                            Elf64_Sym *def_sym = elf_find_symbol_in_so(&so_list[s], sym_name, h);
                            if (def_sym) {
                                mod_id = s + 1;
                                break;
                            }
                        }
                    }
                }
                elf_write_u64_cached(map, dest_vaddr, mod_id, &last_vpage, &last_kptr);
                break;
            }
            case R_X86_64_DTPOFF64: {
                uint64_t offset = rel->r_addend;
                if (sym_idx != 0 && target->symtab && sym_idx < target->sym_count) {
                    Elf64_Sym *sym = &target->symtab[sym_idx];
                    if (sym->st_shndx != 0) {
                        offset += sym->st_value;
                    } else if (sym->st_name < target->str_size) {
                        const char *sym_name = target->strtab + sym->st_name;
                        uint32_t h = elf_hash(sym_name);
                        for (size_t s = 0; s < so_count; s++) {
                            Elf64_Sym *def_sym = elf_find_symbol_in_so(&so_list[s], sym_name, h);
                            if (def_sym) {
                                offset += def_sym->st_value;
                                break;
                            }
                        }
                    }
                }
                elf_write_u64_cached(map, dest_vaddr, offset, &last_vpage, &last_kptr);
                break;
            }
            case R_X86_64_TPOFF64: {
                uint64_t offset = rel->r_addend;
                if (sym_idx != 0 && target->symtab && sym_idx < target->sym_count) {
                    Elf64_Sym *sym = &target->symtab[sym_idx];
                    offset += sym->st_value;
                }
                elf_write_u64_cached(map, dest_vaddr, offset, &last_vpage, &last_kptr);
                break;
            }
            case R_X86_64_COPY:
                if (sym_val && sym_size) {
                    void *tmp_buf = kmalloc(sym_size);
                    if (tmp_buf) {
                        elf_read_user_mem(map, sym_val, tmp_buf, sym_size);
                        elf_write_user_mem(map, dest_vaddr, tmp_buf, sym_size);
                        kfree(tmp_buf);
                    }
                }
                break;
            default:
                break;
            }
        }
    }

    /* Process .rela.plt */
    if (target->jmprel && target->jmprel_count) {
        for (size_t i = 0; i < target->jmprel_count; i++) {
            Elf64_Rela *rel = &target->jmprel[i];
            uint32_t type = ELF64_R_TYPE(rel->r_info);
            uint32_t sym_idx = ELF64_R_SYM(rel->r_info);
            uintptr_t dest_vaddr = target->base_vaddr + rel->r_offset;

            uintptr_t sym_val = 0;
            if (sym_idx != 0 && target->symtab && sym_idx < target->sym_count) {
                Elf64_Sym *sym = &target->symtab[sym_idx];
                if (sym->st_name < target->str_size) {
                    const char *sym_name = target->strtab + sym->st_name;
                    sym_val = elf_resolve_symbol(sym_name, so_list, so_count);
                    if (!sym_val && sym->st_shndx != 0) {
                        sym_val = target->base_vaddr + sym->st_value;
                    }
                }
            }

            if (type == R_X86_64_JUMP_SLOT || type == R_X86_64_GLOB_DAT) {
                elf_write_u64_cached(map, dest_vaddr, sym_val, &last_vpage, &last_kptr);
            } else if (type == R_X86_64_64) {
                elf_write_u64_cached(map, dest_vaddr, sym_val + rel->r_addend, &last_vpage, &last_kptr);
            } else if (type == R_X86_64_RELATIVE) {
                elf_write_u64_cached(map, dest_vaddr, target->base_vaddr + rel->r_addend, &last_vpage, &last_kptr);
            }
        }
    }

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
    uintptr_t dyn_vaddr = 0;
    uintptr_t exe_memsz = 0;
    Elf64_Phdr *exe_phdrs = NULL;
    size_t exe_phnum = 0;

    /* Read program headers to check for PT_INTERP and PT_PHDR */
    if (ehdr.e_phentsize != sizeof(Elf64_Phdr) || !ehdr.e_phnum ||
        ehdr.e_phoff > file->length || ehdr.e_phnum > (file->length - ehdr.e_phoff) / sizeof(Elf64_Phdr)) return -8;
    size_t phdr_size = ehdr.e_phnum * sizeof(Elf64_Phdr);
    Elf64_Phdr *raw_phdrs = (Elf64_Phdr *)kmalloc(phdr_size);
    if (!raw_phdrs) return -12;
    if (file->ops->read(file, ehdr.e_phoff, phdr_size, raw_phdrs) != (ssize_t)phdr_size) {
        kfree(raw_phdrs);
        return -8;
    }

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
    /* The native linker also runs directly for --list. In this case the
     * entry point owns relocation, just as when mapped via PT_INTERP. */
    bool self_relocating = false;
    if (ehdr.e_type == ET_DYN && !info->interp_path[0]) {
        static const struct { uint32_t namesz, descsz, type; char name[12]; } marker =
            {9, 0, 0x535a4c44, "SzpontOS"};
        for (unsigned i = 0; i < ehdr.e_phnum; ++i) {
            const Elf64_Phdr *p = &raw_phdrs[i];
            char note[sizeof(marker)];
            if (p->p_type == PT_NOTE && p->p_filesz == sizeof(note) &&
                p->p_offset <= file->length && sizeof(note) <= file->length - p->p_offset &&
                file->ops->read(file, p->p_offset, sizeof(note), note) == sizeof(note) &&
                !memcmp(note, &marker, sizeof(note))) self_relocating = true;
        }
    }
    kfree(raw_phdrs);

    if (!executable_entry || (info->interp_path[0] && (!phdr_vaddr ||
        (declared_phdr && declared_phdr != phdr_vaddr)))) return -8;
    info->phdr_vaddr = phdr_vaddr;
    info->phnum = ehdr.e_phnum;
    info->phent = ehdr.e_phentsize ? ehdr.e_phentsize : sizeof(Elf64_Phdr);
    info->base_vaddr = exe_base;
    info->entry = exe_base + ehdr.e_entry;
    info->program_entry = info->entry;

    elf_loaded_so_t *loaded_sos = NULL;
    size_t loaded_so_count = 0;
    elf_tls_info_t tls = {0};

    if (elf_load_segments(file, map, exe_base, &exe_memsz, &exe_phdrs, &exe_phnum, &dyn_vaddr, &tls) != 0) {
        klog_error("ELF: Failed to load executable segments!");
        return -8;
    }

    uintptr_t calculated_brk = exe_base + exe_memsz;
    info->brk_start = (calculated_brk > 0x0000000000800000ULL) ? calculated_brk : 0x0000000000800000ULL;
    if (self_relocating) {
        kfree(exe_phdrs);
        return 0;
    }

    /* If an interpreter (e.g. Alpine /lib/ld-musl-x86_64.so.1) is specified and exists, load it */
    vfs_node_t *interp_file = NULL;
    if (info->interp_path[0] != '\0') {
        interp_file = vfs_lookup(info->interp_path);
        if (!interp_file && (!strcmp(info->interp_path, "/lib64/ld-linux-x86-64.so.2") ||
                             !strcmp(info->interp_path, "/lib/ld64.so.1") ||
                             !strcmp(info->interp_path, "/lib/ld.so.1"))) {
            /* Only the old toolchain defaults opt into the kernel linker. */
            info->interp_path[0] = '\0';
        } else if (!interp_file || interp_file->flags != VFS_TYPE_FILE) {
            kfree(exe_phdrs);
            return interp_file ? -13 : -2;
        }
    }

    if (interp_file) {
        Elf64_Ehdr interp_ehdr;
        if (!interp_file->ops || !interp_file->ops->read ||
            interp_file->ops->read(interp_file, 0, sizeof(Elf64_Ehdr), &interp_ehdr) != sizeof(Elf64_Ehdr) ||
            !valid_header(&interp_ehdr) || interp_ehdr.e_type != ET_DYN) {
            klog_error("ELF: Failed to read interpreter header!");
            goto load_failed;
        }

        uintptr_t interp_base = 0x0000710000000000ULL;
        uintptr_t interp_memsz = 0;
        Elf64_Phdr *headers = NULL;
        size_t count = 0;
        if (calculated_brk > interp_base ||
            elf_load_segments(interp_file, map, interp_base, &interp_memsz, &headers, &count, NULL, NULL) != 0) {
            klog_error("ELF: Failed to load interpreter segments!");
            goto load_failed;
        }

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
        kfree(headers);
        if (!entry_ok || !headers_ok) goto load_failed;

        /* For dynamic linker, AT_BASE is the interpreter's base address, and entry is interpreter entry */
        info->base_vaddr = interp_base;
        info->entry = interp_base + interp_ehdr.e_entry;

        kfree(exe_phdrs);
        return 0;
    } else {
        /* Native dynamic loading for SzpontOS binaries */
        loaded_sos = kmalloc(MAX_LOADED_SO * sizeof(elf_loaded_so_t));
        if (!loaded_sos) {
            kfree(exe_phdrs);
            return -12;
        }
        memset(loaded_sos, 0, MAX_LOADED_SO * sizeof(elf_loaded_so_t));
        loaded_sos[0].tls = tls;
        /* Register main executable in loaded_sos[0] */
        strncpy(loaded_sos[0].name, "main", sizeof(loaded_sos[0].name) - 1);
        loaded_sos[0].base_vaddr = exe_base;
        loaded_sos[0].mem_size = exe_memsz;
        loaded_sos[0].dyn_vaddr = dyn_vaddr;
        elf_parse_dynamic(map, dyn_vaddr, exe_base, &loaded_sos[0]);
        loaded_so_count = 1;

        /* Breadth-First-Search resolution for all DT_NEEDED dependencies */
        uintptr_t cur_so_base = SO_BASE_START;
        size_t so_scan_idx = 0;

        while (so_scan_idx < loaded_so_count) {
            elf_loaded_so_t *cur_so = &loaded_sos[so_scan_idx++];
            if (!cur_so->dyn_vaddr || !cur_so->strtab)
                continue;

            Elf64_Dyn dyn;
            uintptr_t cur = cur_so->dyn_vaddr;

            while (1) {
                elf_read_user_mem(map, cur, &dyn, sizeof(Elf64_Dyn));
                if (dyn.d_tag == DT_NULL)
                    break;

                if (dyn.d_tag == DT_NEEDED && loaded_so_count < MAX_LOADED_SO) {
                    if (dyn.d_un.d_val < cur_so->str_size) {
                        const char *so_name = cur_so->strtab + dyn.d_un.d_val;

                        /* Check if already loaded */
                        bool already_loaded = false;
                        for (size_t k = 0; k < loaded_so_count; k++) {
                            if (strcmp(loaded_sos[k].name, so_name) == 0) {
                                already_loaded = true;
                                break;
                            }
                        }

                        if (!already_loaded) {
                            char so_path[256];
                            ksnprintf(so_path, sizeof(so_path), "/lib/%s", so_name);
                            vfs_node_t *so_file = vfs_lookup(so_path);
                            if (!so_file) {
                                ksnprintf(so_path, sizeof(so_path), "/usr/lib/%s", so_name);
                                so_file = vfs_lookup(so_path);
                            }
                            if (!so_file) {
                                ksnprintf(so_path, sizeof(so_path), "/usr/lib/xorg/modules/%s", so_name);
                                so_file = vfs_lookup(so_path);
                            }
                            if (!so_file) {
                                ksnprintf(so_path, sizeof(so_path), "/usr/lib/xorg/modules/drivers/%s", so_name);
                                so_file = vfs_lookup(so_path);
                            }
                            if (!so_file) {
                                ksnprintf(so_path, sizeof(so_path), "/usr/lib/dri/%s", so_name);
                                so_file = vfs_lookup(so_path);
                            }
                            if (!so_file) {
                                ksnprintf(so_path, sizeof(so_path), "/lib/dri/%s", so_name);
                                so_file = vfs_lookup(so_path);
                            }
                            /* Fallback: if so_name contains version suffix like .so.0, strip it */
                            if (!so_file) {
                                char base_name[128];
                                strncpy(base_name, so_name, sizeof(base_name) - 1);
                                base_name[sizeof(base_name) - 1] = '\0';
                                char *so_pos = strstr(base_name, ".so.");
                                if (so_pos) {
                                    *(so_pos + 3) = '\0'; /* Truncate to .so */
                                    ksnprintf(so_path, sizeof(so_path), "/lib/%s", base_name);
                                    so_file = vfs_lookup(so_path);
                                    if (!so_file) {
                                        ksnprintf(so_path, sizeof(so_path), "/usr/lib/%s", base_name);
                                        so_file = vfs_lookup(so_path);
                                    }
                                    if (!so_file) {
                                        ksnprintf(so_path, sizeof(so_path), "/usr/lib/xorg/modules/%s", base_name);
                                        so_file = vfs_lookup(so_path);
                                    }
                                    if (!so_file) {
                                        ksnprintf(so_path, sizeof(so_path), "/usr/lib/dri/%s", base_name);
                                        so_file = vfs_lookup(so_path);
                                    }
                                    if (!so_file) {
                                        ksnprintf(so_path, sizeof(so_path), "/lib/dri/%s", base_name);
                                        so_file = vfs_lookup(so_path);
                                    }
                                }
                            }

                            if (so_file && so_file->flags == VFS_TYPE_FILE) {
                                uintptr_t so_dyn_vaddr = 0;
                                uintptr_t so_memsz = 0;

                                elf_loaded_so_t *so_entry = &loaded_sos[loaded_so_count];
                                if (elf_load_segments(so_file, map, cur_so_base, &so_memsz, NULL, NULL, &so_dyn_vaddr, &so_entry->tls) == 0) {
                                    loaded_so_count++;
                                    strncpy(so_entry->name, so_name, sizeof(so_entry->name) - 1);
                                    so_entry->base_vaddr = cur_so_base;
                                    so_entry->mem_size = so_memsz;
                                    so_entry->dyn_vaddr = so_dyn_vaddr;

                                    elf_parse_dynamic(map, so_dyn_vaddr, cur_so_base, so_entry);
                                    cur_so_base = ALIGN_UP(cur_so_base + so_memsz + PAGE_SIZE, 0x200000); /* 2MB alignment */
                                } else {
                                    klog_error("ELF: Failed to load shared library '%s'!", so_path);
                                    goto load_failed;
                                }
                            } else {
                                klog_warn("ELF: Shared library '%s' not found in /lib or /usr/lib!", so_name);
                                goto load_failed;
                            }
                        }
                    }
                }
                cur += sizeof(Elf64_Dyn);
            }
        }

        /* Apply relocations to all loaded shared libraries in reverse order (dependencies first) */
        for (int i = (int)loaded_so_count - 1; i >= 1; i--) {
            elf_apply_relocations(map, &loaded_sos[i], loaded_sos, loaded_so_count);
        }
        /* Finally apply relocations to main executable */
        elf_apply_relocations(map, &loaded_sos[0], loaded_sos, loaded_so_count);

        /* Populate shared library constructors into libc */
        size_t so_init_count = 0;
        uintptr_t *so_inits = kmalloc(64 * sizeof(uintptr_t));
        if (so_inits) {
            for (int i = (int)loaded_so_count - 1; i >= 1; i--) {
                elf_loaded_so_t *cur_so = &loaded_sos[i];
                if (cur_so->init_func && so_init_count < 64) {
                    so_inits[so_init_count++] = cur_so->init_func;
                }
                if (cur_so->init_array && cur_so->init_array_sz > 0) {
                    size_t num_ptrs = cur_so->init_array_sz / sizeof(uintptr_t);
                    for (size_t p = 0; p < num_ptrs && so_init_count < 64; p++) {
                        uintptr_t fn_ptr = 0;
                        elf_read_user_mem(map, cur_so->init_array + p * sizeof(uintptr_t), &fn_ptr, sizeof(uintptr_t));
                        if (fn_ptr) {
                            so_inits[so_init_count++] = fn_ptr;
                        }
                    }
                }
            }

            if (so_init_count > 0) {
                size_t sym_sz = 0;
                uintptr_t arr_vaddr = elf_resolve_symbol_ext("__szpont_so_init_array", loaded_sos, loaded_so_count, &sym_sz);
                uintptr_t cnt_vaddr = elf_resolve_symbol_ext("__szpont_so_init_count", loaded_sos, loaded_so_count, &sym_sz);
                if (arr_vaddr && cnt_vaddr) {
                    elf_write_user_mem(map, arr_vaddr, so_inits, so_init_count * sizeof(uintptr_t));
                    elf_write_user_mem(map, cnt_vaddr, &so_init_count, sizeof(size_t));
                }
            }
            kfree(so_inits);
        }

        /* Populate TLS module templates into libc */
        szpont_tls_module_t *tls_mods = kmalloc(64 * sizeof(szpont_tls_module_t));
        if (tls_mods) {
            memset(tls_mods, 0, 64 * sizeof(szpont_tls_module_t));
            for (size_t i = 0; i < loaded_so_count && i < 63; i++) {
                tls_mods[i + 1].image = loaded_sos[i].tls.image;
                tls_mods[i + 1].filesz = loaded_sos[i].tls.filesz;
                tls_mods[i + 1].memsz = loaded_sos[i].tls.memsz;
                tls_mods[i + 1].align = loaded_sos[i].tls.align;
            }
            size_t tls_mod_count = loaded_so_count + 1;

            size_t tls_sym_sz = 0;
            uintptr_t tls_arr_vaddr = elf_resolve_symbol_ext("__szpont_tls_modules", loaded_sos, loaded_so_count, &tls_sym_sz);
            uintptr_t tls_cnt_vaddr = elf_resolve_symbol_ext("__szpont_tls_mod_count", loaded_sos, loaded_so_count, &tls_sym_sz);
            if (tls_arr_vaddr && tls_cnt_vaddr) {
                elf_write_user_mem(map, tls_arr_vaddr, tls_mods, 64 * sizeof(szpont_tls_module_t));
                elf_write_user_mem(map, tls_cnt_vaddr, &tls_mod_count, sizeof(size_t));
            }
            kfree(tls_mods);
        }

        /* Export already-loaded objects to libc dlfcn so dlopen skips redundant loads */
        szpont_loaded_so_t *dl_sos = kmalloc(MAX_LOADED_SO * sizeof(szpont_loaded_so_t));
        if (dl_sos) {
            size_t dl_so_count = loaded_so_count;
            if (dl_so_count > MAX_LOADED_SO)
                dl_so_count = MAX_LOADED_SO;
            memset(dl_sos, 0, MAX_LOADED_SO * sizeof(szpont_loaded_so_t));
            for (size_t i = 0; i < dl_so_count; i++) {
                strncpy(dl_sos[i].name, loaded_sos[i].name, sizeof(dl_sos[i].name) - 1);
                dl_sos[i].base_vaddr = loaded_sos[i].base_vaddr;
                dl_sos[i].dyn_vaddr = loaded_sos[i].dyn_vaddr;
                dl_sos[i].tls_mod_id = i + 1;
            }
            size_t dl_sym_sz = 0;
            uintptr_t dl_arr_vaddr = elf_resolve_symbol_ext("__szpont_loaded_sos", loaded_sos, loaded_so_count, &dl_sym_sz);
            uintptr_t dl_cnt_vaddr = elf_resolve_symbol_ext("__szpont_loaded_so_count", loaded_sos, loaded_so_count, &dl_sym_sz);
            if (dl_arr_vaddr && dl_cnt_vaddr) {
                elf_write_user_mem(map, dl_arr_vaddr, dl_sos, dl_so_count * sizeof(szpont_loaded_so_t));
                elf_write_user_mem(map, dl_cnt_vaddr, &dl_so_count, sizeof(size_t));
            }
            kfree(dl_sos);
        }

        /* Clean up temporary kernel heap buffers */
        for (size_t i = 0; i < loaded_so_count; i++) {
            if (loaded_sos[i].symtab)
                kfree(loaded_sos[i].symtab);
            if (loaded_sos[i].strtab)
                kfree(loaded_sos[i].strtab);
            if (loaded_sos[i].hashtab)
                kfree(loaded_sos[i].hashtab);
            if (loaded_sos[i].rela)
                kfree(loaded_sos[i].rela);
            if (loaded_sos[i].jmprel)
                kfree(loaded_sos[i].jmprel);
        }
        kfree(loaded_sos);
        if (exe_phdrs)
            kfree(exe_phdrs);
    }

    return 0;

load_failed:
    for (size_t i = 0; i < loaded_so_count; ++i) {
        kfree(loaded_sos[i].symtab);
        kfree(loaded_sos[i].strtab);
        kfree(loaded_sos[i].hashtab);
        kfree(loaded_sos[i].rela);
        kfree(loaded_sos[i].jmprel);
    }
    kfree(loaded_sos);
    kfree(exe_phdrs);
    return -8;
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
        { AT_BASE, info->interp_path[0] ? info->base_vaddr : 0 },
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
