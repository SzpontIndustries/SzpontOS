/* Process lifetime part of loader.c. All graph mutation, including DTV slot
 * retirement, is serialized. The owner may re-enter through user callbacks. */
static unsigned owner_tid, depth;
static Word argument_count;
static const Word *arguments, *environment;
static bool collecting, exiting;

static void lock(void) {
    unsigned tid = call(SYS_gettid, 0, 0, 0, 0, 0, 0);
    for (;;) {
        unsigned old = 0;
        if (__atomic_compare_exchange_n(&owner_tid, &old, tid, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED) || old == tid)
            break;
        call(SYS_futex, (Word)&owner_tid, 0, old, 0, 0, 0);
    }
    ++depth;
}

static void unlock(void) {
    if (--depth) return;
    __atomic_store_n(&owner_tid, 0, __ATOMIC_RELEASE);
    call(SYS_futex, (Word)&owner_tid, 1, 1, 0, 0, 0);
}

static Object *containing(Word pc, unsigned flags) {
    for (Word i = 0; i <= used; ++i) {
        Object *o = i == used ? &interpreter : active[i];
        for (Word j = 0; j < o->nph; ++j) {
            const Elf64_Phdr *p = o->ph + j;
            if (p->p_type == PT_LOAD && (p->p_flags & flags) == flags &&
                pc - o->base - p->p_vaddr < p->p_memsz) return o;
        }
    }
    return 0;
}

static void validate_callback(Word fn) {
    if (fn && fn != (Word)-1 && !containing(fn, PF_X)) fail("invalid initializer or finalizer", 0);
}

static void invoke(Word fn) {
    if (!fn || fn == (Word)-1) return;
    validate_callback(fn);
    ((void (*)(Word, const Word *, const Word *))fn)(argument_count, arguments, environment);
}

static void prepare(Word first, const unsigned char *random, bool lazy) {
    Word start = ordered;
    visit(active[first]);
    for (Word i = first; i < used; ++i) {
        Object *o = active[i];
        o->group = local_scope;
        assign_tls(o);
        if (lazy) setup_plt(o);
    }
    for (enum Phase phase = RELATIVE; phase <= COPIES; ++phase)
        for (Word i = first; i < used; ++i) relocate(active[i], phase);
    for (Word i = first; i < used; ++i) permissions(active[i]);
    if (!first) start_tls((char **)environment, random);
    for (Word i = start; i < ordered; ++i) {
        relocate(order[i], IFUNCS);
        relocate(order[i], IRELATIVES);
    }
    for (Word i = first; i < used; ++i) {
        Object *o = active[i];
        relro(o);
        for (Word j = 0; j < o->init_array.count; ++j) validate_callback(o->init_array.items[j]);
        for (Word j = 0; j < o->fini_array.count; ++j) validate_callback(o->fini_array.items[j]);
    }
    register_frames(first);
}

static void initialize(Word start) {
    Word end = ordered;
    for (Word i = start; i < end; ++i) {
        Object *o = order[i];
        if (o->initialized) continue;
        o->initialized = true;
        invoke(o->init);
        for (Word j = 0; j < o->init_array.count; ++j) invoke(o->init_array.items[j]);
    }
}

static void finalize(Object *o) {
    if (!o->initialized) return;
    o->initialized = false;
    for (Word j = o->fini_array.count; j; --j) invoke(o->fini_array.items[j-1]);
    invoke(o->fini);
    if (!exiting && finalize_image) finalize_image(o->map, o->span);
}

void ld_fini(void) {
    lock();
    exiting = true;
    for (Word i = ordered; i; --i) finalize(order[i-1]);
    unlock();
}

/* Static layout.count is immutable once pthread_create can run. Dynamic
 * IDs cannot be reused until every thread with a live slot has released it. */
static Word block_size(const szpont_tls_module_t *m) { return up(m->memsz + m->align); }

static void *tls_address(Word id, Word offset) {
    tls_tcb_t *tp = current();
    /* The live DTV slot pins its descriptor, including on other threads. */
    if (id < MAX_TLS_MODULES && tp->dtv[id] && offset <= layout.modules[id].memsz)
        return (char *)tp->dtv[id] + offset;
    lock();
    void *result = 0;
    if (id && id < MAX_TLS_MODULES && tls_owner[id]) {
        const szpont_tls_module_t *m = layout.modules + id;
        if (offset <= m->memsz) {
            if (!tp->dtv[id]) {
                long map = call(SYS_mmap, 0, block_size(m), PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (map >= 0) {
                    Word dst = map + ((m->image - map) & (m->align - 1));
                    for (Word j = 0; j < m->filesz; ++j)
                        ((char *)dst)[j] = ((const char *)m->image)[j];
                    tp->dynamic_maps[id] = (void *)map;
                    tp->dtv[id] = (void *)dst;
                    ++tls_owner[id]->tls_users;
                }
            }
            if (tp->dtv[id]) result = (char *)tp->dtv[id] + offset;
        }
    }
    unlock();
    return result;
}

static void release_slot(Word id) {
    tls_tcb_t *tp = current();
    if (!tp->dynamic_maps[id]) return;
    call(SYS_munmap, (Word)tp->dynamic_maps[id], block_size(layout.modules + id), 0, 0, 0, 0);
    tp->dynamic_maps[id] = tp->dtv[id] = 0;
    --tls_owner[id]->tls_users;
}

static void discard(Object *o) {
    if (o->module) {
        release_slot(o->module);
        tls_owner[o->module] = 0;
    }
    while (o->versions) {
        Version *v = o->versions;
        o->versions = v->next;
        v->next = free_versions;
        free_versions = v;
    }
    if (o->span) call(SYS_munmap, o->map, o->span, 0, 0, 0, 0);
    *o = (Object){0};
}

/* DT_NEEDED forms a graph, not a tree. Include actual relocation providers
 * for lifetime, but never expose them in a handle's dlsym search scope. */
static Word closure(Word mask, bool bindings) {
    Word old;
    do {
        old = mask;
        for (Word i = 0; i < nedges; ++i)
            if (mask & bit(edges[i].from)) mask |= bit(edges[i].to);
        if (bindings) for (Word i = 0; i < used; ++i)
            if (mask & bit(active[i])) mask |= active[i]->bindings;
    } while (old != mask);
    return mask;
}

static void collect(void) {
    if (collecting || exiting || recovery || depth > 1) return;
    collecting = true;
    for (;;) {
        Word roots = 0;
        for (Word i = 0; i < used; ++i) {
            Object *o = active[i];
            if (o->permanent || o->refs || o->pins || o->tls_users > !!current()->dynamic_maps[o->module])
                roots |= bit(o);
        }
        Word live = closure(roots, true), dead = 0;
        for (Word i = 0; i < used; ++i) {
            Object *o = active[i];
            if (live & bit(o)) continue;
            dead |= bit(o);
            o->closing = true;
        }
        if (!dead) break;
        for (Word i = ordered; i; --i) if (order[i-1]->closing) finalize(order[i-1]);
        /* All code, including the unwinder, remains mapped through fini. */
        for (Word i = 0; i < used; ++i) {
            Object *o = active[i];
            if (o->closing && o->unregister) o->unregister(o->frames);
            if (o->parent && o->parent->closing) o->parent = 0;
            o->group &= ~dead;
        }
        Word n = 0;
        for (Word i = 0; i < nedges; ++i)
            if (!edges[i].from->closing) edges[n++] = edges[i];
        nedges = n;
        n = 0;
        for (Word i = 0; i < ordered; ++i) if (!order[i]->closing) order[n++] = order[i];
        ordered = n;
        n = 0;
        for (Word i = 0; i < used; ++i) {
            if (active[i]->closing) { discard(active[i]); ++removals; }
            else active[n++] = active[i];
        }
        used = n;
    }
    collecting = false;
}

static void thread_exit(void) {
    lock();
    collect();
    for (Word i = layout.count + 1; i < MAX_TLS_MODULES; ++i) release_slot(i);
    unlock();
}

static void *pin(void *pc) {
    lock();
    Object *o = containing((Word)pc, 0);
    if (o && (o->permanent || o->closing)) o = 0;
    if (o) ++o->pins;
    unlock();
    return o;
}

static void unpin(void *handle) {
    lock();
    --((Object *)handle)->pins;
    collect();
    unlock();
}

static Object *handle_object(void *handle) {
    for (Word i = 0; i < used; ++i)
        if (active[i] == handle && active[i]->refs) return active[i];
    return 0;
}

typedef struct { Word *slot, value, provider; Object *object; } Binding;

static Binding bind_slot(Object *o, Word index) {
    check(index < o->count[1]);
    const Elf64_Rela *r = o->rela[1] + index;
    Word sym = ELF64_R_SYM(r->r_info);
    check(ELF64_R_TYPE(r->r_info) == R_X86_64_JUMP_SLOT && sym && sym < o->nsym);
    Definition d = resolve(o, o->sym + sym, false);
    Word value = 0;
    if (d.symbol) {
        unsigned type = ELF64_ST_TYPE(d.symbol->st_info);
        check(type != STT_TLS);
        if (type == STT_GNU_IFUNC) {
            Word (*fn)(void) = range(d.owner, d.symbol->st_value, 1, PF_X);
            value = fn();
        } else value = address(d.owner, d.symbol, false);
    }
    return (Binding){target(o, r->r_offset, sizeof(Word)), value, d.owner ? bit(d.owner) : 0, o};
}

static void publish(Binding b) {
    b.object->bindings |= b.provider;
    __atomic_store_n(b.slot, b.value, __ATOMIC_RELEASE);
}

Word ld_bind(Object *o, Word index) {
    lock();
    Binding b = bind_slot(o, index);
    publish(b);
    unlock();
    return b.value;
}

/* Upgrading an existing lazy group must not modify a single live GOT slot
 * until every new definition and every pending PLT entry has succeeded. */
static Binding *pending;
static Word pending_bytes, pending_count;

static void stage_now(Word first) {
    Word count = 0;
    for (Word i = 0; i < first; ++i)
        if (active[i]->lazy && (local_scope & bit(active[i]))) count += active[i]->count[1];
    if (!count) return;
    pending_bytes = up(count * sizeof(Binding));
    long map = call(SYS_mmap, 0, pending_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map < 0) fail("cannot allocate PLT transaction", 0);
    pending = (Binding *)map;
    for (Word i = 0; i < first; ++i) {
        Object *o = active[i];
        if (!o->lazy || !(local_scope & bit(o))) continue;
        for (Word j = 0; j < o->count[1]; ++j)
            if (ELF64_R_TYPE(o->rela[1][j].r_info) == R_X86_64_JUMP_SLOT)
                pending[pending_count++] = bind_slot(o, j);
    }
}

static void finish_now(bool commit) {
    if (!pending) return;
    if (commit) for (Word i = 0; i < pending_count; ++i) {
        publish(pending[i]);
        pending[i].object->lazy = false;
    }
    call(SYS_munmap, (Word)pending, pending_bytes, 0, 0, 0, 0);
    pending = 0;
    pending_count = 0;
}

static int runtime_close(void *handle) {
    lock();
    Object *o = handle_object(handle);
    if (!o || recovery) error("invalid or busy handle", 0, 0);
    else { --o->refs; collect(); }
    int rc = o && !recovery ? 0 : -1;
    unlock();
    return rc;
}

/* Only the appended suffix is writable until commit. Keep the checkpoint
 * outside the setjmp frame's modified locals; no constructors before commit. */
static Object *transaction(const char *file, int flags, void *caller) {
    Word first = used, start = ordered, edge_start = nedges;
    void *checkpoint[5];
    if (__builtin_setjmp(checkpoint)) {
        recovery = 0;
        finish_now(false);
        if (loading_fd >= 0) close_fd(loading_fd);
        while (used > first) discard(active[--used]);
        ordered = start;
        nedges = edge_start;
        local_scope = 0;
        return 0;
    }
    recovery = checkpoint;
    Object *origin = containing((Word)caller, 0);
    Object *root = file ? load(origin ? origin : graph, file, flags & RTLD_NOLOAD) : graph;
    dependencies(first);
    local_scope = closure(bit(root), false);
    for (Word i = 0; i < used; ++i)
        if (active[i]->closing && (local_scope & bit(active[i]))) fail("object unloading", active[i]->path);
    for (Word i = first; i < used; ++i) verify_versions(active[i]);
    if (flags & RTLD_NOW) stage_now(first);
    if (used > first) prepare(first, 0, flags & RTLD_LAZY);
    finish_now(true);
    recovery = 0;
    if (flags & RTLD_GLOBAL) for (Word i = 0; i < used; ++i)
        if (local_scope & bit(active[i])) active[i]->global = true;
    local_scope = 0;
    ++root->refs;
    additions += used - first;
    initialize(start);
    return root;
}

static void *runtime_open(const char *file, int flags, void *caller) {
    lock();
    Object *o = 0;
    int mode = flags & (RTLD_LAZY | RTLD_NOW);
    if (exiting || recovery) error("loader busy", file, 0);
    else if ((mode != RTLD_LAZY && mode != RTLD_NOW) || (flags & ~(mode | RTLD_GLOBAL | RTLD_NOLOAD)))
        error("invalid dlopen mode", file, 0);
    else o = transaction(file, flags, caller);
    collect();
    unlock();
    return o;
}

/* A handle searches breadth first even when an earlier dlopen introduced
 * one of its dependencies out of order. */
static Word scope(Object **list, Object *root) {
    Word seen = bit(root), n = 1;
    list[0] = root;
    for (Word i = 0; i < n; ++i) for (Word j = 0; j < nedges; ++j) {
        Object *o = edges[j].to;
        if (edges[j].from != list[i] || (seen & bit(o))) continue;
        list[n++] = o;
        seen |= bit(o);
    }
    return n;
}

static void *find_symbol(void *handle, const char *name, const char *ver, void *caller) {
    Object *list[MAX_OBJECTS];
    Word n = 0;
    if (!name) fail("invalid symbol name", 0);
    if (handle == RTLD_DEFAULT || handle == RTLD_NEXT || handle == graph) {
        Object *origin = containing((Word)caller, 0);
        if (!origin && handle == RTLD_NEXT) fail("unknown RTLD_NEXT caller", 0);
        Word visible = origin && origin != &interpreter && handle != graph ?
                       origin->group | closure(bit(origin), false) : 0;
        bool skip = handle == RTLD_NEXT;
        for (Word i = 0; i < used; ++i) {
            Object *o = active[i];
            if (skip) { if (o == origin) skip = false; continue; }
            if (o->global || (visible & bit(o))) list[n++] = o;
        }
    } else {
        Object *o = handle_object(handle);
        if (!o) fail("invalid handle", 0);
        n = scope(list, o);
    }
    Version wanted = {.name = ver};
    for (Word i = 0; i < n; ++i) {
        Object *o = list[i];
        const Elf64_Sym *s = lookup(o, name, ver ? &wanted : 0);
        if (!s) continue;
        unsigned type = ELF64_ST_TYPE(s->st_info);
        if (type == STT_TLS) {
            void *p = tls_address(o->module, s->st_value);
            if (!p) fail("cannot allocate TLS", name);
            return p;
        }
        if (type == STT_GNU_IFUNC) {
            void *(*fn)(void) = range(o, s->st_value, 1, PF_X);
            return fn();
        }
        return (void *)address(o, s, false);
    }
    error("undefined symbol", name, ver);
    return 0;
}

static void *runtime_symbol(void *handle, const char *name, const char *ver, void *caller) {
    lock();
    void *checkpoint[5], **previous = recovery;
    void *result = 0;
    if (!__builtin_setjmp(checkpoint)) {
        recovery = checkpoint;
        result = find_symbol(handle, name, ver, caller);
    }
    recovery = previous;
    unlock();
    return result;
}

static int runtime_address(const void *ptr, void *out) {
    Dl_info *info = out;
    lock();
    Object *o = info ? containing((Word)ptr, 0) : 0;
    if (o) {
        Word base = o->base;
        for (Word j = 0; j < o->nph; ++j) if (o->ph[j].p_type == PT_LOAD) {
            base += down(o->ph[j].p_vaddr);
            break;
        }
        *info = (Dl_info){o->path, (void *)base, 0, 0};
        for (Word i = 1; i < o->nsym; ++i) {
            const Elf64_Sym *s = o->sym + i;
            if (!s->st_shndx || s->st_shndx == SHN_ABS || s->st_name >= o->strsz ||
                ELF64_ST_TYPE(s->st_info) == STT_TLS) continue;
            Word addr = o->base + s->st_value;
            if (addr <= (Word)ptr && addr >= (Word)info->dli_saddr &&
                (addr == (Word)ptr || (Word)ptr - addr < s->st_size)) {
                info->dli_saddr = (void *)addr;
                info->dli_sname = o->str + s->st_name;
            }
        }
    }
    unlock();
    return !!o;
}

static int runtime_iterate(phdr_callback_t callback, void *data) {
    lock();
    int rc = 0;
    Word end = used;
    for (Word i = 0; i <= end && !rc; ++i) {
        Object *o = i == end ? &interpreter : active[i];
        struct dl_phdr_info info = {o->base, o == graph ? "" : o->path, o->ph, o->nph,
                                    additions, removals, o->module, current()->dtv[o->module]};
        rc = callback(&info, sizeof(info), data);
    }
    collect();
    unlock();
    return rc;
}

static ld_ops_t operations = {
    SZPONT_LD_ABI, sizeof(ld_ops_t), runtime_open, runtime_symbol, runtime_close,
    runtime_address, runtime_iterate, tls_address, thread_exit, pin, unpin, 0
};
