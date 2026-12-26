/* Private ld.so/libc ABI. x86-64 Variant II: static blocks precede FS:0. */
#ifndef SZPONT_RUNTIME_TLS_H
#define SZPONT_RUNTIME_TLS_H
#include <stdint.h>
#include <stddef.h>

#define MAX_TLS_MODULES 65 /* slot zero is reserved */
typedef struct {
    uintptr_t image;
    size_t filesz, memsz, align; /* also the legacy kernel descriptor */
} szpont_tls_module_t;

typedef struct {
    size_t count, size, align;
    szpont_tls_module_t modules[MAX_TLS_MODULES];
    size_t offset[MAX_TLS_MODULES];
} tls_layout_t;

typedef struct tls_tcb {
    struct tls_tcb *self;
    void **dtv;
    struct __pthread_internal *thread;
    const tls_layout_t *layout;
    void *allocation;
    uintptr_t stack_guard;
    void *slots[MAX_TLS_MODULES];
} tls_tcb_t;

static inline size_t tls_bytes(const tls_layout_t *l) {
    return l->size + l->align - 1 + sizeof(tls_tcb_t);
}

/* Both callers supply zero-filled storage, including all TBSS and padding. */
static inline tls_tcb_t *tls_install(void *memory, const tls_layout_t *l) {
    uintptr_t tp = ((uintptr_t)memory + l->size + l->align - 1) & ~(l->align - 1);
    tls_tcb_t *t = (void *)tp;
    t->self = t;
    t->dtv = t->slots;
    t->allocation = memory;
    t->layout = l;
    for (size_t i = 1; i <= l->count; ++i) {
        const szpont_tls_module_t *m = &l->modules[i];
        unsigned char *dst = (void *)(tp - l->offset[i]);
        t->slots[i] = dst;
        for (size_t j = 0; j < m->filesz; ++j)
            dst[j] = ((const unsigned char *)m->image)[j];
    }
    return t;
}
#endif
