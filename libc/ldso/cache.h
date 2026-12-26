#pragma once
#ifdef BUILD_ROOTFS_CACHE
/* Import only the target ELF format; keep the host's native libc headers. */
#include "../include/elf.h"
#else
#include <elf.h>
#endif
#include <stdbool.h>
#include <stdint.h>

/* Little-endian x86-64 on disk. Store a directory index, never an arbitrary
 * path supplied by the cache. The same scanner builds live and ISO caches. */
#define CACHE_PATH "/etc/ld.so.cache"
#define CACHE_MAGIC 0x434c5a53u
#define CACHE_VERSION 1
#define CACHE_LIMIT 512
static const char *const dirs[] = {"/lib/", "/usr/lib/"};
typedef struct {
    uint64_t size;
    uint32_t dir, reserved;
    char name[256], file[256];
} CacheEntry;
typedef struct {
    uint32_t magic, version, count, checksum;
    CacheEntry entries[CACHE_LIMIT];
} Cache;

/* The scanner and cache use direct struct I/O on both host and target. */
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "SzpontOS ELF64 cache requires a little-endian build"
#endif
_Static_assert(sizeof(Elf64_Ehdr) == 64 && sizeof(Elf64_Phdr) == 56 &&
               sizeof(Elf64_Dyn) == 16, "unexpected ELF64 layout");
_Static_assert(__builtin_offsetof(Cache, entries) == 16 && sizeof(CacheEntry) == 528,
               "unexpected ld.so.cache v1 layout");

static uint32_t checksum(const Cache *c) {
    uint32_t hash = 2166136261u;
    const unsigned char *p = (const void *)c->entries;
    for (unsigned i = 0; i < c->count * sizeof(CacheEntry); ++i)
        hash = (hash ^ p[i]) * 16777619u;
    return hash;
}

static bool component(const char *s) {
    if (!*s || *s == '.') return false;
    for (unsigned i = 0; i < 256; ++i) {
        if (!s[i]) return true;
        if (s[i] == '/') return false;
    }
    return false;
}

static bool valid_cache(const Cache *c, long bytes) {
    if (c->magic != CACHE_MAGIC || c->version != CACHE_VERSION || c->count > CACHE_LIMIT ||
        bytes != (long)(__builtin_offsetof(Cache, entries) + c->count * sizeof(CacheEntry)) ||
        checksum(c) != c->checksum) return false;
    for (unsigned i = 0; i < c->count; ++i) {
        const CacheEntry *e = c->entries + i;
        if (e->dir >= sizeof(dirs)/sizeof(*dirs) || !component(e->file) || !component(e->name)) return false;
    }
    return true;
}

static bool read_exact(int fd, uint64_t offset, void *dst, uint64_t size);

/* Translate DT_STRTAB through a file-backed PT_LOAD. Section headers may
 * have been stripped. Recheck on cache hits to reject replaced libraries. */
static bool scan_so(int fd, uint64_t size, char name[256]) {
    Elf64_Ehdr h;
    Elf64_Phdr ph[128];
    if (size < sizeof(h) || !read_exact(fd, 0, &h, sizeof(h))) return false;
    const unsigned char *id = h.e_ident;
    if (id[0] != 127 || id[1] != 'E' || id[2] != 'L' || id[3] != 'F' ||
        id[EI_CLASS] != ELFCLASS64 || id[EI_DATA] != ELFDATA2LSB || id[EI_VERSION] != EV_CURRENT ||
        h.e_machine != EM_X86_64 || h.e_type != ET_DYN || h.e_version != EV_CURRENT ||
        h.e_ehsize != sizeof(h) || h.e_phentsize != sizeof(*ph) || h.e_phnum > 128 ||
        h.e_phoff > size || h.e_phnum * sizeof(*ph) > size - h.e_phoff ||
        !read_exact(fd, h.e_phoff, ph, h.e_phnum * sizeof(*ph))) return false;
    const Elf64_Phdr *dyn = 0;
    for (unsigned i = 0; i < h.e_phnum; ++i) {
        const Elf64_Phdr *p = ph + i;
        if (p->p_type == PT_INTERP || p->p_offset > size || p->p_filesz > size - p->p_offset) return false;
        if (p->p_type == PT_LOAD && (p->p_filesz > p->p_memsz || p->p_vaddr + p->p_memsz < p->p_vaddr)) return false;
        if (p->p_type == PT_DYNAMIC) dyn = p;
    }
    Elf64_Dyn tags[256];
    if (!dyn || dyn->p_filesz > sizeof(tags) || dyn->p_filesz % sizeof(*tags) ||
        !read_exact(fd, dyn->p_offset, tags, dyn->p_filesz)) return false;
    uint64_t str = 0, len = 0, off = 0, sym = 0;
    unsigned n = dyn->p_filesz / sizeof(*tags), j = 0;
    for (; j < n && tags[j].d_tag; ++j) {
        uint64_t v = tags[j].d_un.d_val;
        switch (tags[j].d_tag) {
        case DT_STRTAB: str = v; break;
        case DT_STRSZ: len = v; break;
        case DT_SYMTAB: sym = v; break;
        case DT_SONAME: off = v; break;
        }
    }
    if (j == n || !str || !sym || off >= len) return false;
    for (unsigned i = 0; i < h.e_phnum; ++i) {
        const Elf64_Phdr *p = ph + i;
        if (p->p_type != PT_LOAD || !(p->p_flags & PF_R) || str < p->p_vaddr ||
            len > p->p_filesz || str - p->p_vaddr > p->p_filesz - len) continue;
        if (!off) { name[0] = 0; return true; }
        uint64_t bytes = len - off < 256 ? len - off : 256;
        if (!read_exact(fd, p->p_offset + (str - p->p_vaddr) + off, name, bytes)) return false;
        for (unsigned k = 0; k < bytes; ++k)
            if (!name[k]) return component(name);
        return false;
    }
    return false;
}
