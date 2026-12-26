/* SzpontOS x86-64 dynamic linker. No libc or TLS before handoff. */
#include <link.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include "cache.h"
#include "../../libc/src/pthread/tls.h"

typedef uintptr_t Word;
enum { PAGE = 4096, MAX_PH = 128, MAX_OBJECTS = 64, MAX_IMAGE = 256 << 20,
       DT_GNU_HASH = 0x6ffffef5, SHN_ABS = 0xfff1, PATH_CAP = 4096,
       DT_VERSYM = 0x6ffffff0, DT_VERDEF = 0x6ffffffc, DT_VERDEFNUM,
       DT_VERNEED, DT_VERNEEDNUM };

static long call(long nr, Word a, Word b, Word c, Word d, Word e, Word f) {
    register Word r10 __asm__("r10") = d;
    register Word r8 __asm__("r8") = e;
    register Word r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "+a"(nr) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory", "cc");
    return nr;
}

static void output(int fd, const char *s) {
    Word n = 0;
    while (s[n]) ++n;
    while (n) {
        long done = call(SYS_write, fd, (Word)s, n, 0, 0, 0);
        if (done == -4) continue;
        if (done <= 0) break;
        n -= done;
        s += done;
    }
}

static void print(const char *s) { output(2, s); }

/* Recovery is installed only while holding the recursive loader lock. */
static void **recovery;
static long loading_fd = -1;

static tls_tcb_t *current(void) {
    tls_tcb_t *tp;
    __asm__ volatile("movq %%fs:0,%0" : "=r"(tp));
    return tp;
}

static void error(const char *reason, const char *detail, const char *version) {
    tls_tcb_t *tp = current();
    const char *parts[] = {reason, detail ? ": " : "", detail, version ? "@" : "", version};
    Word n = 0;
    for (unsigned i = 0; i < 5; ++i)
        for (const char *s = parts[i]; s && *s && n < sizeof(tp->dl_error)-1; ++s)
            tp->dl_error[n++] = *s;
    tp->dl_error[n] = 0;
    tp->dl_pending = 1;
}

static _Noreturn void fail(const char *reason, const char *detail) {
    if (recovery) {
        error(reason, detail, 0);
        __builtin_longjmp(recovery, 1);
    }
    print("ld-szpontos: ");
    print(reason);
    if (detail) { print(": "); print(detail); }
    print("\n");
    call(SYS_exit, 127, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

static void check(bool ok) {
    if (!ok) fail("invalid or unsupported ELF", 0);
}

static bool equal(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static Word down(Word x) { return x & ~(Word)(PAGE - 1); }
static Word up(Word x) { return down(x + PAGE - 1); }

typedef struct Version {
    const char *name, *provider;
    unsigned index;
    bool weak;
    struct Version *next;
} Version;

typedef struct { const Word *items; Word count; } Array;
typedef struct Object {
    Word base, nph, ndyn, nsym, strsz;
    const Elf64_Phdr *ph;
    const Elf64_Dyn *dyn;
    const Elf64_Sym *sym;
    const char *str, *name, *soname;
    const char *rpath, *runpath;
    char path[PATH_CAP];
    Word dev, ino;
    struct Object *parent;
    const uint16_t *versym;
    Version *versions;
    const uint32_t *buckets, *chains;
    Word nbucket, first;
    bool gnu;
    const Elf64_Rela *rela[2];
    Word count[2];
    Array relr, preinit, init_array, fini_array;
    Word init, fini, module;
    const Elf64_Phdr *tls;
    bool visited, indirect, global, permanent, closing, initialized;
    Word map, span, refs, pins, tls_users, bindings;
    Word got, group;
    bool lazy, bind_now;
    const void *frames;
    void (*unregister)(const void *);
} Object;

static Object graph[MAX_OBJECTS];
static Object interpreter;
static Elf64_Phdr headers[MAX_OBJECTS][MAX_PH];
/* Stable slots for handles and dependency edges; dense lists preserve order. */
static Object *active[MAX_OBJECTS], *order[MAX_OBJECTS];
static Object *tls_owner[MAX_TLS_MODULES];
static Word additions, removals, local_scope;
static ld_ops_t operations;
static image_finalizer_t finalize_image;
static Word bit(const Object *o) { return 1UL << (o - graph); }
static Word ordered;
static tls_layout_t layout;
static tls_tcb_t *initial_tp;
static Word used;
static struct { Object *from, *to; const char *alias; } edges[2048];
static Word nedges;
static bool secure, listing;
static const char *library_path;
static Cache cache;

/* All dynamic addresses are object-relative. Never accept an address in a
 * hole, a neighbouring object, or a write into a read-only load segment. */
static void *range(const Object *o, Word v, Word size, unsigned flags) {
    for (Word i = 0; i < o->nph; ++i) {
        const Elf64_Phdr *p = o->ph + i;
        if (p->p_type == PT_LOAD && (p->p_flags & flags) == flags && v >= p->p_vaddr &&
            size <= p->p_memsz && v - p->p_vaddr <= p->p_memsz - size)
            return (void *)(o->base + v);
    }
    fail("ELF address outside segment", o->name);
}

static const char *string(const Object *o, Word offset) {
    check(offset < o->strsz);
    return o->str + offset; /* last byte verified by parse() */
}

static void hashes(Object *o, Word sysv, Word gnu) {
    if (sysv) {
        const uint32_t *h = range(o, sysv, 8, PF_R);
        o->nbucket = h[0];
        o->nsym = h[1];
        check(o->nbucket && o->nsym);
        range(o, sysv, 4 * (2 + o->nbucket + o->nsym), PF_R);
        o->buckets = h + 2;
        o->chains = o->buckets + o->nbucket;
        return;
    }
    check(gnu != 0);
    const uint32_t *h = range(o, gnu, 16, PF_R);
    o->gnu = true;
    o->nbucket = h[0];
    o->first = h[1];
    check(o->nbucket && h[2] && !(h[2] & (h[2] - 1)));
    Word bytes = 16 + 8UL * h[2] + 4 * o->nbucket;
    range(o, gnu, bytes, PF_R);
    o->buckets = h + 4 + 2UL * h[2]; /* skip optional bloom acceleration */
    o->chains = o->buckets + o->nbucket;
    Word last = 0;
    for (Word i = 0; i < o->nbucket; ++i) {
        Word index = o->buckets[i];
        check(!index || index >= o->first);
        if (index > last) last = index;
    }
    /* GNU hash has no nchain: the final nonempty bucket ends at dynsym's end. */
    o->nsym = o->first;
    if (last) {
        do {
            range(o, gnu, bytes + 4 * (last - o->first + 1), PF_R);
        } while (!(o->chains[last++ - o->first] & 1));
        o->nsym = last;
    }
}

typedef struct { uint16_t rev, flags, index, count; uint32_t hash, aux, next; } VerDef;
typedef struct { uint16_t rev, count; uint32_t file, aux, next; } VerNeed;
typedef struct { uint32_t name, next; } DefAux;
typedef struct { uint32_t hash; uint16_t flags, index; uint32_t name, next; } NeedAux;

static uint32_t symbol_hash(const char *name, bool gnu) {
    uint32_t hash = gnu ? 5381 : 0;
    for (const unsigned char *s = (const unsigned char *)name; *s; ++s) {
        if (gnu) hash = hash * 33 + *s;
        else {
            hash = (hash << 4) + *s;
            uint32_t high = hash & 0xf0000000U;
            hash = (hash ^ (high >> 24)) & ~high;
        }
    }
    return hash;
}

static const Version *version(const Object *o, unsigned index) {
    if (index < 2) return 0;
    for (const Version *v = o->versions; v; v = v->next)
        if (v->index == index) return v;
    return 0;
}

static Word advance(Word addr, Word offset, Word minimum) {
    check(offset >= minimum && !(offset & 3) && addr + offset > addr);
    return addr + offset;
}

static Version *free_versions;

static void versions(Object *o, Word addr, Word count, bool need) {
    static Version pool[4096];
    static Word allocated;
    check(!!addr == !!count && count <= 4096 && !(addr & 3));
    while (count--) {
        Word aux, n, next, size = need ? sizeof(VerNeed) : sizeof(VerDef);
        const char *provider = 0;
        unsigned index = 0;
        uint32_t hash = 0;
        if (need) {
            const VerNeed *v = range(o, addr, size, PF_R);
            check(v->rev == 1 && v->count);
            provider = string(o, v->file);
            check(*provider);
            aux = advance(addr, v->aux, size);
            n = v->count;
            next = v->next;
        } else {
            const VerDef *v = range(o, addr, size, PF_R);
            check(v->rev == 1 && v->count && v->index && v->index < 0x8000);
            check((v->index == 1) == !!(v->flags & 1));
            hash = v->hash;
            index = v->index;
            aux = advance(addr, v->aux, size);
            n = v->count;
            next = v->next;
        }
        for (Word j = 0; j < n; ++j) {
            Word step, bytes = need ? sizeof(NeedAux) : sizeof(DefAux);
            const char *name;
            bool weak = false;
            if (need) {
                const NeedAux *a = range(o, aux, bytes, PF_R);
                name = string(o, a->name);
                index = a->index & 0x7fff;
                hash = a->hash;
                check(index >= 2);
                weak = a->flags & 2;
                step = a->next;
            } else {
                const DefAux *a = range(o, aux, bytes, PF_R);
                name = string(o, a->name);
                step = a->next;
            }
            check(*name && !!step == (j + 1 < n));
            if (need || !j) {
                check(hash == symbol_hash(name, false));
                check(!version(o, index) && (free_versions || allocated < sizeof(pool)/sizeof(*pool)));
                Version *v = free_versions;
                if (v) free_versions = v->next;
                else v = pool + allocated++;
                *v = (Version){name, provider, index, weak, o->versions};
                o->versions = v;
            }
            if (step) aux = advance(aux, step, bytes);
        }
        check(!!next == !!count);
        if (next) addr = advance(addr, next, size);
    }
}

static Array array(const Object *o, Word addr, Word bytes) {
    check(!(bytes % sizeof(Word)) && !(addr % sizeof(Word)) && (addr || !bytes));
    return (Array){bytes ? range(o, addr, bytes, PF_R) : 0, bytes / sizeof(Word)};
}

static void parse(Object *o) {
    Word tags[DT_RELRENT + 1] = {0}, gnu = 0, seen = 0;
    Word ver[4] = {0}, vs = 0;
    bool rpath = false, runpath = false;
    for (Word i = 0; i < o->nph; ++i) {
        const Elf64_Phdr *p = o->ph + i;
        if (p->p_type == PT_TLS) {
            check(!o->tls && p->p_filesz <= p->p_memsz && p->p_memsz <= MAX_IMAGE &&
                  p->p_align <= MAX_IMAGE && !(p->p_align & (p->p_align - 1)));
            if (p->p_filesz) range(o, p->p_vaddr, p->p_filesz, PF_R);
            o->tls = p;
        }
        if (p->p_type != PT_DYNAMIC) continue;
        check(!o->dyn && p->p_filesz && !(p->p_filesz % sizeof(Elf64_Dyn)));
        o->dyn = range(o, p->p_vaddr, p->p_filesz, PF_R);
        Word limit = p->p_filesz / sizeof(*o->dyn);
        for (; o->ndyn < limit; ++o->ndyn) {
            const Elf64_Dyn *d = o->dyn + o->ndyn;
            if (!d->d_tag) break;
            if (d->d_tag == DT_GNU_HASH) gnu = d->d_un.d_ptr;
            if (d->d_tag == DT_RPATH) rpath = true;
            if (d->d_tag == DT_RUNPATH) runpath = true;
            if (d->d_tag == DT_BIND_NOW || (d->d_tag == DT_FLAGS && (d->d_un.d_val & 8)) ||
                (d->d_tag == 0x6ffffffb && (d->d_un.d_val & 1))) o->bind_now = true;
            if (d->d_tag == DT_VERSYM) {
                check(!vs && d->d_un.d_ptr && !(d->d_un.d_ptr & 1));
                vs = d->d_un.d_ptr;
            }
            if (d->d_tag >= DT_VERDEF && d->d_tag <= DT_VERNEEDNUM) {
                Word k = d->d_tag - DT_VERDEF;
                check(!ver[k] && d->d_un.d_val);
                ver[k] = d->d_un.d_val;
            }
            if ((Word)d->d_tag <= DT_RELRENT && d->d_tag != DT_NEEDED) {
                Word bit = 1UL << d->d_tag;
                check(!(seen & bit));
                seen |= bit;
                tags[d->d_tag] = d->d_un.d_val;
            }
            check(d->d_tag != DT_TEXTREL);
        }
        check(o->ndyn < limit);
    }
    check(o->dyn && tags[DT_STRTAB] && tags[DT_STRSZ] && tags[DT_SYMTAB] &&
          tags[DT_SYMENT] == sizeof(Elf64_Sym) && !tags[DT_RELSZ]);
    o->strsz = tags[DT_STRSZ];
    o->got = tags[DT_PLTGOT];
    o->str = range(o, tags[DT_STRTAB], o->strsz, PF_R);
    check(!o->str[0] && !o->str[o->strsz - 1]);
    if (tags[DT_SONAME]) o->soname = string(o, tags[DT_SONAME]);
    if (runpath) o->runpath = string(o, tags[DT_RUNPATH]);
    else if (rpath) o->rpath = string(o, tags[DT_RPATH]);
    hashes(o, tags[DT_HASH], gnu);
    /* An empty GNU hash omits all imports, including their symbol count. */
    if (o->gnu && o->nsym == o->first && tags[DT_STRTAB] > tags[DT_SYMTAB]) {
        Word bytes = tags[DT_STRTAB] - tags[DT_SYMTAB];
        if (!(bytes % sizeof(Elf64_Sym)) && bytes / sizeof(Elf64_Sym) > o->nsym)
            o->nsym = bytes / sizeof(Elf64_Sym);
    }
    o->sym = range(o, tags[DT_SYMTAB], o->nsym * sizeof(*o->sym), PF_R);
    versions(o, ver[0], ver[1], false);
    versions(o, ver[2], ver[3], true);
    check(vs || !o->versions);
    if (vs) {
        o->versym = range(o, vs, o->nsym * sizeof(uint16_t), PF_R);
        for (Word i = 0; i < o->nsym; ++i) {
            unsigned k = o->versym[i] & 0x7fff;
            const Version *v = version(o, k);
            check(k < 2 || (v && (o->sym[i].st_shndx || v->provider)));
        }
    }
    o->preinit = array(o, tags[DT_PREINIT_ARRAY], tags[DT_PREINIT_ARRAYSZ]);
    o->init_array = array(o, tags[DT_INIT_ARRAY], tags[DT_INIT_ARRAYSZ]);
    o->fini_array = array(o, tags[DT_FINI_ARRAY], tags[DT_FINI_ARRAYSZ]);
    if (tags[DT_INIT]) o->init = (Word)range(o, tags[DT_INIT], 1, PF_X);
    if (tags[DT_FINI]) o->fini = (Word)range(o, tags[DT_FINI], 1, PF_X);
    Word packed = (1UL << DT_RELR) | (1UL << DT_RELRSZ) | (1UL << DT_RELRENT);
    if (seen & packed) {
        check((seen & packed) == packed && tags[DT_RELRENT] == sizeof(Word));
        o->relr = array(o, tags[DT_RELR], tags[DT_RELRSZ]);
    }
    check(!(seen & (1UL << DT_RELAENT)) || tags[DT_RELAENT] == sizeof(Elf64_Rela));
    for (unsigned i = 0; i < 2; ++i) {
        unsigned size_tag = i ? DT_PLTRELSZ : DT_RELASZ;
        Word bytes = tags[size_tag], addr = tags[i ? DT_JMPREL : DT_RELA];
        check(!addr || (seen & (1UL << size_tag)));
        if (!bytes) continue;
        check(addr && !(addr & 7) && !(bytes % sizeof(Elf64_Rela)) &&
              (i ? tags[DT_PLTREL] == DT_RELA : tags[DT_RELAENT] == sizeof(Elf64_Rela)));
        o->rela[i] = range(o, addr, bytes, PF_R);
        o->count[i] = bytes / sizeof(Elf64_Rela);
        check(!o->relr.count || addr + bytes <= tags[DT_RELR] || tags[DT_RELR] + tags[DT_RELRSZ] <= addr);
    }
    check(!o->count[0] || !o->count[1] || tags[DT_RELA] + tags[DT_RELASZ] <= tags[DT_JMPREL] ||
          tags[DT_JMPREL] + tags[DT_PLTRELSZ] <= tags[DT_RELA]);
}

static void protect(Word start, Word end, int prot) {
    if (end > start && call(SYS_mprotect, start, end - start, prot, 0, 0, 0) < 0)
        fail("mprotect failed", 0);
}

static void permissions(const Object *o) {
    for (Word i = 0; i < o->nph; ++i) {
        const Elf64_Phdr *p = o->ph + i;
        if (p->p_type != PT_LOAD || !p->p_memsz) continue;
        int prot = (p->p_flags & PF_R ? PROT_READ : 0) | (p->p_flags & PF_W ? PROT_WRITE : 0) |
                   (p->p_flags & PF_X ? PROT_EXEC : 0);
        protect(o->base + down(p->p_vaddr), o->base + up(p->p_vaddr + p->p_memsz), prot);
    }
}

static void relro(const Object *o) {
    for (Word i = 0; i < o->nph; ++i) {
        const Elf64_Phdr *p = o->ph + i;
        if (p->p_type != PT_GNU_RELRO || !p->p_memsz) continue;
        Word start = (Word)range(o, p->p_vaddr, p->p_memsz, PF_R);
        protect(down(start), down(start + p->p_memsz), PROT_READ);
    }
}

static bool read_exact(int fd, Word offset, void *dst, Word size) {
    while (size) {
        long n = call(SYS_pread64, fd, (Word)dst, size, offset, 0, 0);
        if (n == -4) continue;
        if (n <= 0 || (Word)n > size) return false;
        dst = (char *)dst + n;
        offset += n;
        size -= n;
    }
    return true;
}

static void read_at(int fd, Word offset, void *dst, Word size) {
    check(read_exact(fd, offset, dst, size));
}

static void close_fd(long fd) { loading_fd = -1; call(SYS_close, fd, 0, 0, 0, 0, 0); }
static long open_path(const char *path) { return call(SYS_open, (Word)path, 0, 0, 0, 0, 0); }

static void read_cache(void) {
    if (secure) return;
    long fd = open_path(CACHE_PATH);
    if (fd < 0) return;
    long n = call(SYS_lseek, fd, 0, 2, 0, 0, 0);
    if (n <= 0 || (Word)n > sizeof(cache) || !read_exact(fd, 0, &cache, n) || !valid_cache(&cache, n))
        cache.count = 0;
    close_fd(fd);
}

static bool prefix(const char *s, const char *key) {
    while (*key) if (*s++ != *key++) return false;
    return true;
}

static Word append(char *path, Word n, const char *s, Word len) {
    while (len && *s) {
        check(n < PATH_CAP - 1);
        path[n++] = *s++;
        --len;
    }
    path[n] = 0;
    return n;
}

static Word expand(char *path, const Object *owner, const char *s, const char *end) {
    Word origin = 0, n = 0;
    for (Word i = 0; owner->path[i]; ++i)
        if (owner->path[i] == '/') origin = i ? i : 1;
    path[0] = 0;
    while (*s && s != end) {
        unsigned token = prefix(s, "${ORIGIN}") ? 9 : prefix(s, "$ORIGIN") ? 7 : 0;
        if (token) {
            check(!secure);
            n = append(path, n, origin ? owner->path : ".", origin ? origin : 1);
            s += token;
        } else n = append(path, n, s++, 1);
    }
    return n;
}

static long search(char *path, const Object *owner, const char *list, const char *name) {
    if (!list) return -1;
    do {
        const char *end = list;
        while (*end && *end != ':') ++end;
        Word n = expand(path, owner, list, end);
        if (n && path[n-1] != '/') n = append(path, n, "/", 1);
        append(path, n, name, PATH_CAP);
        long fd = open_path(path);
        if (fd >= 0) return fd;
        if (!*end) break;
        list = end + 1;
    } while (true);
    return -1;
}

static long find_library(char *path, const Object *owner, const char *raw) {
    char expanded[PATH_CAP];
    check(expand(expanded, owner, raw, 0));
    const char *name = expanded;
    for (const char *s = name; *s; ++s) {
        if (*s != '/') continue;
        if (secure && !((prefix(name, dirs[0]) && component(name + 5)) ||
                        (prefix(name, dirs[1]) && component(name + 9))))
            fail("untrusted dependency", name);
        append(path, 0, name, PATH_CAP);
        return open_path(path);
    }
    long fd;
    if (!secure) {
        if (!owner->runpath) {
            for (const Object *p = owner; p; p = p->parent) {
                fd = search(path, p, p->rpath, name);
                if (fd >= 0) return fd;
            }
        }
        fd = search(path, graph, library_path, name);
        if (fd >= 0) return fd;
        fd = search(path, owner, owner->runpath, name);
        if (fd >= 0) return fd;
    }
    for (unsigned i = 0; i < cache.count; ++i) {
        const CacheEntry *e = cache.entries + i;
        if (!equal(name, e->name)) continue;
        fd = search(path, owner, dirs[e->dir], e->file);
        if (fd < 0) continue;
        char soname[256];
        long size = call(SYS_lseek, fd, 0, 2, 0, 0, 0);
        if (size > 0 && (Word)size == e->size && scan_so(fd, size, soname) &&
            equal(name, *soname ? soname : e->file)) return fd;
        close_fd(fd);
    }
    for (unsigned i = 0; i < sizeof(dirs)/sizeof(*dirs); ++i) {
        fd = search(path, owner, dirs[i], name);
        if (fd >= 0) return fd;
    }
    return -1;
}

static void header(const Elf64_Ehdr *h, bool program) {
    const unsigned char *id = h->e_ident;
    check(id[0] == 127 && id[1] == 'E' && id[2] == 'L' && id[3] == 'F' &&
          id[EI_CLASS] == ELFCLASS64 && id[EI_DATA] == ELFDATA2LSB && id[EI_VERSION] == EV_CURRENT &&
          h->e_version == EV_CURRENT && (h->e_type == ET_DYN || (program && h->e_type == ET_EXEC)) && h->e_machine == EM_X86_64 &&
          h->e_ehsize == sizeof(*h) && h->e_phentsize == sizeof(Elf64_Phdr) &&
          h->e_phnum && h->e_phnum <= MAX_PH);
}

/* Linux and SzpontOS share syscall numbers but differ in stat field widths. */
static bool linux_stat;
static void identity(int fd, Word *dev, Word *ino) {
    union { struct stat native; Word linux_fields[18]; } st;
    check(call(SYS_fstat, fd, (Word)&st, 0, 0, 0, 0) == 0);
    *dev = linux_stat ? st.linux_fields[0] : st.native.st_dev;
    *ino = linux_stat ? st.linux_fields[1] : st.native.st_ino;
}

static Object *load(Object *owner, const char *name, bool noload) {
    bool plain = true;
    for (const char *s = name; *s; ++s) if (*s == '/' || *s == '$') plain = false;
    if (plain) {
        for (Word i = 0; i < used; ++i)
            if (active[i]->soname && equal(name, active[i]->soname)) return active[i];
        for (Word i = 0; i < nedges; ++i)
            if (equal(name, edges[i].alias)) return edges[i].to;
    }
    char path[PATH_CAP];
    if (!owner) append(path, 0, name, PATH_CAP);
    long fd = owner ? find_library(path, owner, name) : open_path(path);
    if (fd < 0) fail("cannot open", name);
    loading_fd = fd;
    Word dev, ino;
    identity(fd, &dev, &ino);
    for (Word i = 0; i < used; ++i) {
        if ((ino && active[i]->ino == ino && active[i]->dev == dev) || (!ino && equal(path, active[i]->path))) {
            close_fd(fd);
            return active[i];
        }
    }
    if (noload) fail("not loaded", name);
    check(used < MAX_OBJECTS);
    long len = call(SYS_lseek, fd, 0, 2, 0, 0, 0);
    Elf64_Ehdr h;
    check(len >= (long)sizeof(h));
    read_at(fd, 0, &h, sizeof(h));
    header(&h, !owner);
    Word bytes = h.e_phnum * sizeof(Elf64_Phdr);
    check(h.e_phoff <= (Word)len && bytes <= len - h.e_phoff);
    Object *o = graph;
    while (o->ph) ++o;
    active[used++] = o;
    o->ph = headers[o - graph];
    read_at(fd, h.e_phoff, headers[o - graph], bytes);
    append(o->path, 0, path, PATH_CAP);
    o->name = listing ? name : o->path;
    o->dev = dev;
    o->ino = ino;
    o->parent = owner;
    o->nph = h.e_phnum;
    Word end = 0, align = PAGE;
    bool dynamic = false;
    for (Word i = 0; i < o->nph; ++i) {
        const Elf64_Phdr *p = o->ph + i;
        check(!owner || p->p_type != PT_INTERP);
        if (p->p_type == PT_DYNAMIC) dynamic = true;
        if (p->p_type != PT_LOAD) continue;
        Word a = p->p_align;
        check(p->p_filesz <= p->p_memsz && p->p_offset <= (Word)len && p->p_filesz <= len - p->p_offset &&
              p->p_vaddr < MAX_IMAGE && p->p_memsz <= MAX_IMAGE - p->p_vaddr &&
              !(a & (a - 1)) && a <= MAX_IMAGE &&
              !((p->p_vaddr - p->p_offset) & ((a > PAGE ? a : PAGE) - 1)));
        if (!p->p_memsz) continue;
        check(down(p->p_vaddr) >= end);
        if (a > align) align = a;
        end = up(p->p_vaddr + p->p_memsz);
    }
    check(end);
    if (!dynamic && !owner && listing) {
        close_fd(fd);
        output(1, "statically linked\n");
        return o;
    }
    /* Reserve once without MAP_FIXED. Anonymous pages supply zeroed BSS,
     * including both partial pages; only file-backed bytes are read in. */
    Word span = end + align - PAGE;
    long map = call(SYS_mmap, 0, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map < 0) fail("cannot map", name);
    o->map = map;
    o->span = span;
    o->base = (map + align - 1) & ~(align - 1);
    Word cursor = map;
    for (Word i = 0; i < o->nph; ++i) {
        const Elf64_Phdr *p = o->ph + i;
        if (p->p_type != PT_LOAD || !p->p_memsz) continue;
        Word dst = o->base + p->p_vaddr;
        protect(cursor, down(dst), PROT_NONE);
        read_at(fd, p->p_offset, (void *)dst, p->p_filesz);
        cursor = up(dst + p->p_memsz);
    }
    protect(cursor, map + span, PROT_NONE);
    close_fd(fd);
    parse(o);
    return o;
}

static bool matches(const Object *o, Word index, const Version *wanted) {
    unsigned tag = o->versym ? o->versym[index] : 1;
    if (!(tag & 0x7fff)) return false;
    if (!wanted) return !(tag & 0x8000);
    const Version *v = version(o, tag & 0x7fff);
    return v && equal(wanted->name, v->name);
}

static const Elf64_Sym *lookup(const Object *o, const char *name, const Version *wanted) {
    uint32_t hash = symbol_hash(name, o->gnu);
    Word index = o->buckets[hash % o->nbucket];
    const Elf64_Sym *weak = 0;
    for (Word steps = 0; index; ++steps) {
        check(steps < o->nsym && index >= o->first && index < o->nsym);
        uint32_t chain = o->chains[index - o->first];
        const Elf64_Sym *s = o->sym + index;
        unsigned bind = ELF64_ST_BIND(s->st_info), visibility = s->st_other & 3;
        if ((!o->gnu || (chain | 1) == (hash | 1)) && s->st_shndx &&
            (bind == STB_GLOBAL || bind == STB_WEAK || bind == STB_GNU_UNIQUE) && (visibility == 0 || visibility == 3) &&
            equal(name, string(o, s->st_name)) && matches(o, index, wanted)) {
            if (bind != STB_WEAK) return s;
            if (!weak) weak = s;
        }
        if (o->gnu && (chain & 1)) break;
        index = o->gnu ? index + 1 : chain;
    }
    return weak;
}

static Word address(const Object *o, const Elf64_Sym *s, bool copy) {
    if (!copy && s->st_shndx == SHN_ABS) return s->st_value;
    return (Word)range(o, s->st_value, s->st_size, copy ? PF_R : 0);
}

static _Noreturn void missing(const Object *o, const char *name, const Version *wanted) {
    if (recovery) {
        error("undefined symbol", name, wanted ? wanted->name : 0);
        __builtin_longjmp(recovery, 1);
    }
    print("ld-szpontos: "); print(o->path); print(": undefined symbol: "); print(name);
    if (wanted) { print("@"); print(wanted->name); }
    print("\n");
    call(SYS_exit, 127, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

typedef struct { const Object *owner; const Elf64_Sym *symbol; } Definition;

static Definition resolve(const Object *o, const Elf64_Sym *ref, bool copy) {
    unsigned tag = o->versym ? o->versym[ref - o->sym] & 0x7fff : 1;
    const Version *wanted = version(o, tag);
    if (!copy && ref->st_shndx && (!tag || ELF64_ST_BIND(ref->st_info) == STB_LOCAL || (ref->st_other & 3)))
        return (Definition){o, ref};
    const char *name = string(o, ref->st_name);
    const Elf64_Sym *best = 0;
    const Object *provider = 0;
    /* Normal references see the executable's interposing COPY definition.
     * Only the COPY source lookup must skip the executable. */
    for (Word i = copy ? 1 : 0; i < used; ++i) {
        if ((active[i]->closing && !o->closing) || (!active[i]->global && !((local_scope | o->group) & bit(active[i])))) continue;
        const Elf64_Sym *s = lookup(active[i], name, wanted);
        if (!s) continue;
        if (!best || ELF64_ST_BIND(s->st_info) != STB_WEAK) {
            best = s;
            provider = active[i];
        }
        if (ELF64_ST_BIND(s->st_info) != STB_WEAK) break;
    }
    if (best) {
        check(!copy || (best->st_size >= ref->st_size && (best->st_other & 3) != 3));
        return (Definition){provider, best};
    }
    if (ELF64_ST_BIND(ref->st_info) == STB_WEAK) return (Definition){0};
    missing(o, name, wanted);
}

static void verify_versions(const Object *o) {
    for (const Version *v = o->versions; v; v = v->next) {
        if (!v->provider || v->weak) continue;
        bool found = false;
        for (Word j = 0; j < nedges; ++j) {
            const Object *p = edges[j].to;
            if (edges[j].from != o || !(equal(edges[j].alias, v->provider) ||
                (p->soname && equal(p->soname, v->provider)))) continue;
            for (const Version *def = p->versions; def; def = def->next)
                if (!def->provider && def->index > 1 && equal(v->name, def->name)) found = true;
        }
        if (found) continue;
        bool optional = false;
        for (Word i = 1; i < o->nsym; ++i) {
            if ((o->versym[i] & 0x7fff) != v->index) continue;
            if (ELF64_ST_BIND(o->sym[i].st_info) != STB_WEAK)
                missing(o, string(o, o->sym[i].st_name), v);
            optional = true;
        }
        if (!optional) missing(o, v->provider, v);
    }
    if (!listing || !o->versym) return;
    for (Word i = 1; i < o->nsym; ++i) {
        const Elf64_Sym *s = o->sym + i;
        if (!s->st_shndx && (o->versym[i] & 0x7fff) >= 2) resolve(o, s, false);
    }
}

/* Mark on entry to cut cycles. Postorder is independent of BFS symbol scope. */
static void visit(Object *o) {
    if (o->visited) return;
    o->visited = true;
    for (Word i = 0; i < nedges; ++i)
        if (edges[i].from == o) visit(edges[i].to);
    order[ordered++] = o;
}

static void assign_tls(Object *o) {
    const Elf64_Phdr *p = o->tls;
    if (!p) return;
    Word a = p->p_align ? p->p_align : 1;
    Word residue = p->p_vaddr & (a - 1);
    if (initial_tp) {
        Word id = layout.count + 1;
        while (id < MAX_TLS_MODULES && tls_owner[id]) ++id;
        check(id < MAX_TLS_MODULES);
        o->module = id;
    } else {
        o->module = ++layout.count;
        /* The executable must be first: local-exec offsets are link-time constants. */
        layout.size = ((layout.size + p->p_memsz + residue + a - 1) & ~(a - 1)) - residue;
        check(layout.size <= MAX_IMAGE);
        if (a > layout.align) layout.align = a;
        layout.offset[o->module] = layout.size;
    }
    tls_owner[o->module] = o;
    layout.modules[o->module] = (szpont_tls_module_t){o->base + p->p_vaddr, p->p_filesz, p->p_memsz, a};
}

void ld_fini(void);

static void start_tls(char **env, const unsigned char *random) {
    long mem = call(SYS_mmap, 0, tls_bytes(&layout), PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem < 0) fail("cannot allocate initial TLS", 0);
    tls_tcb_t *tp = tls_install((void *)mem, &layout);
    initial_tp = tp;
    if (random) for (unsigned i = 1; i < sizeof(Word); ++i)
        tp->stack_guard |= (Word)random[i] << (8 * i);
    check(!call(SYS_arch_prctl, 0x1002 /* ARCH_SET_FS */, (Word)tp, 0, 0, 0, 0));
    for (Word i = 1; i < used; ++i) {
        Object *o = active[i];
        if (!o->soname || !equal(o->soname, "libc.so")) continue;
        const Elf64_Sym *s = lookup(o, "__szpont_tls_start", 0);
        if (s) {
            image_finalizer_t (*start)(tls_tcb_t *, char **, void (*)(void), const ld_ops_t *) = range(o, s->st_value, 1, PF_X);
            finalize_image = start(tp, env, ld_fini, &operations);
        }
    }
}

/* The freestanding libgcc unwinder has no dl_iterate_phdr backend. GCC's
 * hosted crtbegin assumes one, so publish GNU ld's PC-relative frame lists. */
static void register_frames(Word first) {
    void (*unreg)(const void *) = 0;
    Word provider = 0;
    void (*reg)(const void *) = 0;
    for (Word i = 1; i < used && !reg; ++i) {
        const Object *o = active[i];
        const Elf64_Sym *s = lookup(o, "__register_frame", 0);
        const Elf64_Sym *u = lookup(o, "__deregister_frame", 0);
        if (s && u && ELF64_ST_TYPE(s->st_info) == STT_FUNC) {
            reg = range(o, s->st_value, 1, PF_X);
            unreg = range(o, u->st_value, 1, PF_X);
            provider = bit(o);
        }
    }
    if (!reg) return;
    for (Word i = first; i < used; ++i) {
        Object *o = active[i];
        for (Word j = 0; j < o->nph; ++j) {
            const Elf64_Phdr *p = o->ph + j;
            if (p->p_type != PT_GNU_EH_FRAME || p->p_filesz < 8) continue;
            const unsigned char *h = range(o, p->p_vaddr, 8, PF_R);
            if (h[0] != 1 || h[1] != 0x1b) continue; /* DW_EH_PE_pcrel | sdata4 */
            int32_t delta;
            __builtin_memcpy(&delta, h + 4, sizeof(delta));
            Word pos = p->p_vaddr + 4 + delta;
            const void *frames = range(o, pos, 4, PF_R);
            for (;;) {
                /* Without crtend, GNU ld may end the final FDE exactly at
                 * p_memsz. Only the zero-filled tail of our anonymous page
                 * can stand in for the missing four-byte terminator. */
                bool padded = false;
                for (Word k = 0; o->span && k < o->nph; ++k) {
                    const Elf64_Phdr *load = o->ph + k;
                    if (load->p_type == PT_LOAD && pos == load->p_vaddr + load->p_memsz &&
                        up(pos) - pos >= 4) padded = true;
                }
                if (padded) break;
                uint32_t bytes;
                __builtin_memcpy(&bytes, range(o, pos, 4, PF_R), 4);
                if (!bytes) break;
                check(bytes >= 4 && bytes < MAX_IMAGE);
                range(o, pos, 4UL + bytes, PF_R);
                pos += 4UL + bytes;
            }
            if (pos != (Word)frames - o->base) {
                o->frames = frames;
                o->bindings |= provider;
            }
            break;
        }
    }
    for (Word i = first; i < used; ++i) {
        Object *o = active[i];
        if (o->frames) {
            reg(o->frames);
            o->unregister = unreg;
        }
    }
}

static void *target(const Object *o, Word offset, Word bytes) {
    Word dst = (Word)range(o, offset, bytes, PF_W);
    /* Relocations must not change records still to be interpreted. */
    Word start = (Word)o->relr.items;
    check(dst + bytes <= start || dst >= start + o->relr.count * sizeof(Word));
    for (unsigned i = 0; i < 2; ++i) {
        start = (Word)o->rela[i];
        check(dst + bytes <= start || dst >= start + o->count[i] * sizeof(Elf64_Rela));
    }
    return (void *)dst;
}

static void packed_relative(const Object *o) {
    Word cursor = 0;
    for (Word i = 0; i < o->relr.count; ++i) {
        Word entry = o->relr.items[i];
        if (!(entry & 1)) {
            check(!(entry & 7) && entry >= cursor && entry + 8 > entry);
            Word *dst = target(o, entry, sizeof(Word));
            *dst += o->base;
            cursor = entry + 8;
        } else {
            check(cursor && cursor + 63 * 8 > cursor);
            for (Word bits = entry >> 1; bits; bits &= bits - 1) {
                Word *dst = target(o, cursor + 8 * __builtin_ctzl(bits), sizeof(Word));
                *dst += o->base;
            }
            cursor += 63 * 8;
        }
    }
}

static Word tls_value(Definition d, Word type, Word addend) {
    if (!d.owner) return type == R_X86_64_DTPMOD64 ? 0 : addend;
    Word id = d.owner->module;
    check(id && (!d.symbol || ELF64_ST_TYPE(d.symbol->st_info) == STT_TLS));
    if (type == R_X86_64_DTPMOD64) return id;
    check(type != R_X86_64_TPOFF64 || id <= layout.count);
    Word value = d.symbol ? d.symbol->st_value : 0;
    check(value <= layout.modules[id].memsz &&
          (!d.symbol || d.symbol->st_size <= layout.modules[id].memsz - value));
    return value + addend - (type == R_X86_64_TPOFF64 ? layout.offset[id] : 0);
}

enum Phase { BOOTSTRAP, RELATIVE, SYMBOLS, COPIES, IFUNCS, IRELATIVES };

/* A resolver can itself initialize a pointer in .tdata. Mirror only that
 * slot, preserving other TLS writes made by resolvers on the initial TP. */
static void store_indirect(const Object *o, Word *dst, Word value) {
    __builtin_memcpy(dst, &value, sizeof(value));
    if (!o->module || o->module > layout.count) return;
    const szpont_tls_module_t *m = &layout.modules[o->module];
    Word offset = (Word)dst - m->image;
    if (m->filesz >= sizeof(value) && offset <= m->filesz - sizeof(value))
        __builtin_memcpy((char *)initial_tp->dtv[o->module] + offset, &value, sizeof(value));
}

extern void ld_trampoline(void);

static void setup_plt(Object *o) {
    if (o->bind_now || !o->got || !o->count[1]) return;
    /* A full RELRO GOT cannot be patched after publication. */
    for (Word i = 0; i < o->count[1]; ++i) {
        const Elf64_Rela *r = o->rela[1] + i;
        if (ELF64_R_TYPE(r->r_info) != R_X86_64_JUMP_SLOT) continue;
        for (Word j = 0; j < o->nph; ++j) {
            const Elf64_Phdr *p = o->ph + j;
            if (p->p_type == PT_GNU_RELRO && r->r_offset >= down(p->p_vaddr) &&
                r->r_offset < down(p->p_vaddr + p->p_memsz)) return;
        }
    }
    Word *got = target(o, o->got, 3 * sizeof(Word));
    got[1] = (Word)o;
    got[2] = (Word)ld_trampoline;
    o->lazy = true;
}

static void relocate(Object *o, enum Phase phase) {
    if (phase <= RELATIVE) packed_relative(o);
    if (phase == IFUNCS && !o->indirect) return;
    for (unsigned table = 0; table < 2; ++table) {
        for (Word i = 0; i < o->count[table]; ++i) {
            const Elf64_Rela *r = &o->rela[table][i];
            Word type = ELF64_R_TYPE(r->r_info), index = ELF64_R_SYM(r->r_info);
            if (type == R_X86_64_NONE) continue;
            if (type == R_X86_64_RELATIVE) {
                if (phase == BOOTSTRAP || phase == RELATIVE) {
                    check(index == 0);
                    Word *dst = target(o, r->r_offset, sizeof(Word));
                    *dst = o->base + r->r_addend;
                }
                continue;
            }
            check(phase != BOOTSTRAP);
            if (type == R_X86_64_IRELATIVE) {
                check(!index);
                Word *dst = target(o, r->r_offset, sizeof(Word));
                Word (*fn)(void) = range(o, r->r_addend, 1, PF_X);
                if (phase == IRELATIVES) store_indirect(o, dst, fn());
                continue;
            }
            bool copy = type == R_X86_64_COPY;
            if (copy ? phase != COPIES : (phase != SYMBOLS && phase != IFUNCS)) continue;
            check(index < o->nsym);
            const Elf64_Sym *ref = o->sym + index;
            if (o->lazy && table && type == R_X86_64_JUMP_SLOT) {
                if (phase == SYMBOLS) {
                    check(index && !(r->r_offset & 7));
                    string(o, ref->st_name);
                    Word *slot = target(o, r->r_offset, sizeof(Word));
                    *slot = (Word)range(o, *slot, 1, PF_X);
                }
                continue;
            }
            Definition d = index ? resolve(o, ref, copy) : (Definition){o, 0};
            if (d.owner && d.owner != o) o->bindings |= bit(d.owner);
            unsigned kind = d.symbol ? ELF64_ST_TYPE(d.symbol->st_info) : STT_NOTYPE;
            if (copy) {
                check(o == graph && index && ref->st_value == r->r_offset && kind != STT_TLS && kind != STT_GNU_IFUNC);
                unsigned char *dst = target(o, r->r_offset, ref->st_size);
                const unsigned char *src = d.symbol ? (void *)address(d.owner, d.symbol, true) : 0;
                for (Word j = 0; j < ref->st_size; ++j) dst[j] = src ? src[j] : 0;
            } else {
                Word *dst = target(o, r->r_offset, sizeof(Word));
                if (type == R_X86_64_DTPMOD64 || type == R_X86_64_DTPOFF64 || type == R_X86_64_TPOFF64) {
                    if (phase == SYMBOLS) *dst = tls_value(d, type, r->r_addend);
                    continue;
                }
                check(type == R_X86_64_64 || type == R_X86_64_GLOB_DAT || type == R_X86_64_JUMP_SLOT);
                check(kind != STT_TLS);
                Word value = 0;
                if (kind == STT_GNU_IFUNC) {
                    Word (*fn)(void) = range(d.owner, d.symbol->st_value, 1, PF_X);
                    o->indirect = true;
                    if (phase != IFUNCS) continue;
                    value = fn();
                } else if (phase == IFUNCS) continue;
                else if (d.symbol) value = address(d.owner, d.symbol, false);
                if (type == R_X86_64_64) value += r->r_addend;
                if (phase == IFUNCS) store_indirect(o, dst, value);
                else __builtin_memcpy(dst, &value, sizeof(value));
            }
        }
    }
}

static void dependencies(Word first) {
    /* Appending while scanning produces the process-wide BFS lookup scope. */
    for (Word i = first; i < used; ++i) {
        Object *o = active[i];
        for (Word j = 0; j < o->ndyn; ++j) {
            if (o->dyn[j].d_tag != DT_NEEDED) continue;
            check(nedges < sizeof(edges)/sizeof(*edges));
            const char *name = string(o, o->dyn[j].d_un.d_val);
            edges[nedges].from = o;
            edges[nedges].alias = name;
            edges[nedges].to = load(o, name, false);
            ++nedges;
        }
    }

}

#include "runtime.h"

static void main_object(const Word *aux) {
    Object *main = graph;
    active[0] = main;
    used = 1;
    main->name = (const char *)aux[AT_EXECFN];
    check(main->name && *main->name);
    append(main->path, 0, main->name, PATH_CAP);
    int fd = open_path(main->path);
    if (fd >= 0) {
        identity(fd, &main->dev, &main->ino);
        close_fd(fd);
    }
    main->ph = (void *)aux[AT_PHDR];
    main->nph = aux[AT_PHNUM];
    bool found = false;
    for (Word i = 0; i < main->nph; ++i) {
        const Elf64_Phdr *p = main->ph + i;
        if (p->p_type != PT_PHDR) continue;
        check(!found && p->p_vaddr <= aux[AT_PHDR]);
        main->base = aux[AT_PHDR] - p->p_vaddr;
        found = true;
    }
    check(found && aux[AT_ENTRY] >= main->base);
    range(main, aux[AT_PHDR] - main->base, main->nph * sizeof(Elf64_Phdr), PF_R);
    range(main, aux[AT_ENTRY] - main->base, 1, PF_X);
    parse(main);
}

Word ld_start(const Word *stack, Word base) {
    Word argc = stack[0];
    const Word *argv = stack + 1;
    check(!argv[argc]);
    const Word *envp = argv + argc + 1;
    while (*envp) ++envp;
    Word aux[AT_EXECFN + 1] = {0};
    for (const Word *a = envp + 1; a[0] != AT_NULL; a += 2)
        if (a[0] <= AT_EXECFN) aux[a[0]] = a[1];
    check((!aux[AT_BASE] || aux[AT_BASE] == base) && aux[AT_PAGESZ] == PAGE && aux[AT_ENTRY] && aux[AT_PHDR] &&
          aux[AT_PHENT] == sizeof(Elf64_Phdr) && aux[AT_PHNUM] && aux[AT_PHNUM] <= MAX_PH);

    const Elf64_Ehdr *h = (void *)base;
    header(h, false);
    interpreter.base = base;
    interpreter.ph = (void *)(base + h->e_phoff);
    interpreter.nph = h->e_phnum;
    interpreter.permanent = true;
    parse(&interpreter);
    relocate(&interpreter, BOOTSTRAP);
    permissions(&interpreter);
    relro(&interpreter);

    char uts[512];
    linux_stat = !call(SYS_uname, (Word)uts, 0, 0, 0, 0, 0) && equal(uts, "Linux");
    operations.linux_stat = linux_stat;
    secure = aux[AT_SECURE] != 0;
    listing = !aux[AT_BASE];
    if (!secure) {
        for (const Word *p = argv + argc + 1; p < envp; ++p)
            if (prefix((const char *)*p, "LD_LIBRARY_PATH=")) library_path = (const char *)*p + 16;
    }
    if (listing) {
        if (argc != 3 || !equal((const char *)argv[1], "--list")) fail("usage: ld.so --list PROGRAM", 0);
        load(0, (const char *)argv[2], false);
    } else {
        main_object(aux);
        for (Word i = 0; i < graph->nph; ++i) {
            const Elf64_Phdr *p = graph->ph + i;
            if (p->p_type != PT_INTERP) continue;
            const char *path = range(graph, p->p_vaddr, p->p_filesz, PF_R);
            check(p->p_filesz && !path[p->p_filesz-1]);
            append(interpreter.path, 0, path, PATH_CAP);
        }
    }
    read_cache();
    dependencies(0);
    for (Word i = 0; i < used; ++i) {
        active[i]->global = active[i]->permanent = true;
        verify_versions(active[i]);
    }
    if (listing) {
        for (Word i = 1; i < used; ++i) {
            output(1, active[i]->name); output(1, " => "); output(1, active[i]->path); output(1, "\n");
        }
        call(SYS_exit, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    layout.align = 16;
    arguments = argv;
    environment = argv + argc + 1;
    argument_count = argc;
    prepare(0, (const unsigned char *)aux[AT_RANDOM], false);
    additions = used + 1;
    lock();
    for (Word j = 0; j < graph->preinit.count; ++j) invoke(graph->preinit.items[j]);
    initialize(0);
    collect();
    unlock();
    return aux[AT_ENTRY];
}
