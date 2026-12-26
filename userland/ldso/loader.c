/* SzpontOS x86-64 eager dynamic linker. No libc or TLS before handoff. */
#include <elf.h>
#include <stdbool.h>
#include <sys/mman.h>
#include <sys/syscall.h>

typedef uintptr_t Word;
enum { PAGE = 4096, MAX_PH = 128, MAX_OBJECTS = 64, MAX_IMAGE = 256 << 20,
       DT_GNU_HASH = 0x6ffffef5, SHN_ABS = 0xfff1 };

static long call(long nr, Word a, Word b, Word c, Word d, Word e, Word f) {
    register Word r10 __asm__("r10") = d;
    register Word r8 __asm__("r8") = e;
    register Word r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "+a"(nr) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory", "cc");
    return nr;
}

static void print(const char *s) {
    Word n = 0;
    while (s[n]) ++n;
    call(SYS_write, 2, (Word)s, n, 0, 0, 0);
}

static _Noreturn void fail(const char *reason, const char *detail) {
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

typedef struct {
    Word base, nph, ndyn, nsym, strsz;
    const Elf64_Phdr *ph;
    const Elf64_Dyn *dyn;
    const Elf64_Sym *sym;
    const char *str, *name, *soname;
    const uint32_t *buckets, *chains;
    Word nbucket, first;
    bool gnu;
    const Elf64_Rela *rela[2];
    Word count[2];
} Object;

static Object graph[MAX_OBJECTS];
static Word used;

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

static void parse(Object *o) {
    Word tags[DT_FLAGS + 1] = {0}, gnu = 0;
    for (Word i = 0; i < o->nph; ++i) {
        const Elf64_Phdr *p = o->ph + i;
        if (p->p_type != PT_DYNAMIC) continue;
        check(!o->dyn && p->p_filesz && !(p->p_filesz % sizeof(Elf64_Dyn)));
        o->dyn = range(o, p->p_vaddr, p->p_filesz, PF_R);
        Word limit = p->p_filesz / sizeof(*o->dyn);
        for (; o->ndyn < limit; ++o->ndyn) {
            const Elf64_Dyn *d = o->dyn + o->ndyn;
            if (!d->d_tag) break;
            if (d->d_tag == DT_GNU_HASH) gnu = d->d_un.d_ptr;
            if ((Word)d->d_tag <= DT_FLAGS) tags[d->d_tag] = d->d_un.d_val;
            check(d->d_tag != DT_TEXTREL && d->d_tag != 36 /* DT_RELR */);
        }
        check(o->ndyn < limit);
    }
    check(o->dyn && tags[DT_STRTAB] && tags[DT_STRSZ] && tags[DT_SYMTAB] &&
          tags[DT_SYMENT] == sizeof(Elf64_Sym) && !tags[DT_RELSZ]);
    o->strsz = tags[DT_STRSZ];
    o->str = range(o, tags[DT_STRTAB], o->strsz, PF_R);
    check(!o->str[0] && !o->str[o->strsz - 1]);
    if (tags[DT_SONAME]) o->soname = string(o, tags[DT_SONAME]);
    hashes(o, tags[DT_HASH], gnu);
    o->sym = range(o, tags[DT_SYMTAB], o->nsym * sizeof(*o->sym), PF_R);
    for (unsigned i = 0; i < 2; ++i) {
        Word bytes = tags[i ? DT_PLTRELSZ : DT_RELASZ];
        if (!bytes) continue;
        Word addr = tags[i ? DT_JMPREL : DT_RELA];
        check(addr && !(bytes % sizeof(Elf64_Rela)) &&
              (i ? tags[DT_PLTREL] == DT_RELA : tags[DT_RELAENT] == sizeof(Elf64_Rela)));
        o->rela[i] = range(o, addr, bytes, PF_R);
        o->count[i] = bytes / sizeof(Elf64_Rela);
    }
}

static void protect(Word start, Word end, int prot) {
    if (end > start && call(SYS_mprotect, start, end - start, prot, 0, 0, 0) < 0)
        fail("mprotect failed", 0);
}

static void finish(const Object *o) {
    for (Word i = 0; i < o->nph; ++i) {
        const Elf64_Phdr *p = o->ph + i;
        if (p->p_type != PT_LOAD || !p->p_memsz) continue;
        int prot = (p->p_flags & PF_R ? PROT_READ : 0) | (p->p_flags & PF_W ? PROT_WRITE : 0) |
                   (p->p_flags & PF_X ? PROT_EXEC : 0);
        protect(o->base + down(p->p_vaddr), o->base + up(p->p_vaddr + p->p_memsz), prot);
    }
    for (Word i = 0; i < o->nph; ++i) {
        const Elf64_Phdr *p = o->ph + i;
        if (p->p_type != PT_GNU_RELRO || !p->p_memsz) continue;
        Word start = (Word)range(o, p->p_vaddr, p->p_memsz, PF_R);
        protect(down(start), down(start + p->p_memsz), PROT_READ);
    }
}

static void read_at(long fd, Word offset, void *dst, Word size) {
    while (size) {
        long n = call(SYS_pread64, fd, (Word)dst, size, offset, 0, 0);
        if (n == -4) continue;
        check(n > 0 && (Word)n <= size);
        dst = (char *)dst + n;
        offset += n;
        size -= n;
    }
}

/* The directory pointers themselves are RELATIVE relocations. They are first
 * read after the interpreter has relocated and sealed its own data. */
static const char *const dirs[] = {"/lib/", "/usr/lib/"};

static long open_library(const char *name) {
    char path[272];
    check(*name && !equal(name, ".") && !equal(name, ".."));
    for (Word i = 0; i < sizeof(dirs)/sizeof(*dirs); ++i) {
        Word n = 0;
        for (const char *s = dirs[i]; *s; ++s) path[n++] = *s;
        for (const char *s = name; *s; ++s) {
            check(*s != '/' && n < sizeof(path) - 1);
            path[n++] = *s;
        }
        path[n] = 0;
        long fd = call(SYS_open, (Word)path, 0, 0, 0, 0, 0);
        if (fd >= 0) return fd;
    }
    fail("cannot open library", name);
}

static void header(const Elf64_Ehdr *h) {
    const unsigned char *id = h->e_ident;
    check(id[0] == 127 && id[1] == 'E' && id[2] == 'L' && id[3] == 'F' &&
          id[EI_CLASS] == ELFCLASS64 && id[EI_DATA] == ELFDATA2LSB && id[EI_VERSION] == EV_CURRENT &&
          h->e_version == EV_CURRENT && h->e_type == ET_DYN && h->e_machine == EM_X86_64 &&
          h->e_ehsize == sizeof(*h) && h->e_phentsize == sizeof(Elf64_Phdr) &&
          h->e_phnum && h->e_phnum <= MAX_PH);
}

static void load(const char *name) {
    /* Keep immutable copies outside the relocated images. Share the header
     * budget across libraries instead of preallocating MAX_PH per object. */
    static Elf64_Phdr headers[1024];
    static Word consumed;
    for (Word i = 0; i < used; ++i)
        if ((graph[i].name && equal(name, graph[i].name)) ||
            (graph[i].soname && equal(name, graph[i].soname))) return;
    check(used < MAX_OBJECTS);
    long fd = open_library(name);
    long len = call(SYS_lseek, fd, 0, 2, 0, 0, 0);
    Elf64_Ehdr h;
    check(len >= (long)sizeof(h));
    read_at(fd, 0, &h, sizeof(h));
    header(&h);
    Word bytes = h.e_phnum * sizeof(Elf64_Phdr);
    check(h.e_phoff <= (Word)len && bytes <= len - h.e_phoff);
    check(consumed + h.e_phnum <= sizeof(headers)/sizeof(*headers));
    read_at(fd, h.e_phoff, headers + consumed, bytes);
    Object *o = &graph[used];
    o->name = name;
    o->ph = headers + consumed;
    consumed += h.e_phnum;
    ++used;
    o->nph = h.e_phnum;
    Word end = 0, align = PAGE;
    for (Word i = 0; i < o->nph; ++i) {
        const Elf64_Phdr *p = o->ph + i;
        check(p->p_type != PT_INTERP);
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
    /* Reserve once without MAP_FIXED. Anonymous pages supply zeroed BSS,
     * including both partial pages; only file-backed bytes are read in. */
    Word span = end + align - PAGE;
    long map = call(SYS_mmap, 0, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map < 0) fail("cannot map", name);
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
    call(SYS_close, fd, 0, 0, 0, 0, 0);
    parse(o);
}

static const Elf64_Sym *lookup(const Object *o, const char *name) {
    uint32_t hash = o->gnu ? 5381 : 0;
    for (const unsigned char *s = (const unsigned char *)name; *s; ++s) {
        if (o->gnu) hash = hash * 33 + *s;
        else {
            hash = (hash << 4) + *s;
            uint32_t high = hash & 0xf0000000U;
            hash = (hash ^ (high >> 24)) & ~high;
        }
    }
    Word index = o->buckets[hash % o->nbucket];
    for (Word steps = 0; index; ++steps) {
        check(steps < o->nsym && index >= o->first && index < o->nsym);
        uint32_t chain = o->chains[index - o->first];
        const Elf64_Sym *s = o->sym + index;
        unsigned bind = ELF64_ST_BIND(s->st_info), visibility = s->st_other & 3;
        if ((!o->gnu || (chain | 1) == (hash | 1)) && s->st_shndx &&
            (bind == STB_GLOBAL || bind == STB_WEAK) && (visibility == 0 || visibility == 3) &&
            equal(name, string(o, s->st_name))) return s;
        if (o->gnu && (chain & 1)) break;
        index = o->gnu ? index + 1 : chain;
    }
    return 0;
}

static Word address(const Object *o, const Elf64_Sym *s, bool copy) {
    if (!copy && s->st_shndx == SHN_ABS) return s->st_value;
    return (Word)range(o, s->st_value, s->st_size, copy ? PF_R : 0);
}

static Word resolve(const Object *o, const Elf64_Sym *ref, bool copy) {
    if (!copy && ref->st_shndx && (ELF64_ST_BIND(ref->st_info) == STB_LOCAL || (ref->st_other & 3)))
        return address(o, ref, false);
    const char *name = string(o, ref->st_name);
    /* Normal references see the executable's interposing COPY definition.
     * Only the COPY source lookup must skip the executable. */
    for (Word i = copy ? 1 : 0; i < used; ++i) {
        const Elf64_Sym *s = lookup(&graph[i], name);
        if (!s) continue;
        check(!copy || s->st_size >= ref->st_size);
        return address(&graph[i], s, copy);
    }
    if (ELF64_ST_BIND(ref->st_info) == STB_WEAK) return 0;
    fail("undefined symbol", name);
}

enum Phase { BOOTSTRAP, RELATIVE, SYMBOLS, COPIES };

static void relocate(const Object *o, enum Phase phase) {
    for (unsigned table = 0; table < 2; ++table) {
        for (Word i = 0; i < o->count[table]; ++i) {
            const Elf64_Rela *r = &o->rela[table][i];
            Word type = ELF64_R_TYPE(r->r_info), index = ELF64_R_SYM(r->r_info);
            if (type == R_X86_64_NONE) continue;
            if (type == R_X86_64_RELATIVE) {
                if (phase == BOOTSTRAP || phase == RELATIVE) {
                    check(index == 0);
                    Word *dst = range(o, r->r_offset, sizeof(Word), PF_W);
                    *dst = o->base + r->r_addend;
                }
                continue;
            }
            check(phase != BOOTSTRAP);
            bool copy = type == R_X86_64_COPY;
            if (phase != (copy ? COPIES : SYMBOLS)) continue;
            check(index < o->nsym);
            const Elf64_Sym *ref = o->sym + index;
            if (copy) {
                check(o == graph && index && ref->st_value == r->r_offset);
                unsigned char *dst = range(o, r->r_offset, ref->st_size, PF_W);
                const unsigned char *src = (void *)resolve(o, ref, true);
                for (Word j = 0; j < ref->st_size; ++j) dst[j] = src ? src[j] : 0;
            } else {
                check(type == R_X86_64_64 || type == R_X86_64_GLOB_DAT || type == R_X86_64_JUMP_SLOT);
                Word *dst = range(o, r->r_offset, sizeof(Word), PF_W);
                Word value = index ? resolve(o, ref, false) : 0;
                *dst = type == R_X86_64_64 ? value + r->r_addend : value;
            }
        }
    }
}

Word ld_start(const Word *stack) {
    Word argc = stack[0];
    const Word *argv = stack + 1;
    check(!argv[argc]);
    const Word *envp = argv + argc + 1;
    while (*envp) ++envp;
    Word aux[AT_ENTRY + 1] = {0};
    for (const Word *a = envp + 1; a[0] != AT_NULL; a += 2)
        if (a[0] <= AT_ENTRY) aux[a[0]] = a[1];
    check(aux[AT_BASE] && aux[AT_PAGESZ] == PAGE && aux[AT_ENTRY] && aux[AT_PHDR] &&
          aux[AT_PHENT] == sizeof(Elf64_Phdr) && aux[AT_PHNUM] && aux[AT_PHNUM] <= MAX_PH);

    const Elf64_Ehdr *h = (void *)aux[AT_BASE];
    header(h);
    Object self = {.base = aux[AT_BASE], .ph = (void *)(aux[AT_BASE] + h->e_phoff), .nph = h->e_phnum};
    parse(&self);
    relocate(&self, BOOTSTRAP);
    finish(&self);

    Object *main = graph;
    used = 1;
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
    /* Appending while scanning produces the process-wide BFS lookup scope. */
    for (Word i = 0; i < used; ++i) {
        const Object *o = graph + i;
        for (Word j = 0; j < o->ndyn; ++j)
            if (o->dyn[j].d_tag == DT_NEEDED) load(string(o, o->dyn[j].d_un.d_val));
    }
    for (enum Phase phase = RELATIVE; phase <= COPIES; ++phase)
        for (Word i = 0; i < used; ++i) relocate(graph + i, phase);
    for (Word i = 0; i < used; ++i) finish(graph + i);
    return aux[AT_ENTRY];
}
