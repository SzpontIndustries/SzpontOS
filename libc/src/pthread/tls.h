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
    void *dynamic_maps[MAX_TLS_MODULES];
    char dl_error[512];
    int dl_pending;
} tls_tcb_t;

struct dl_phdr_info;
typedef int (*phdr_callback_t)(struct dl_phdr_info *, size_t, void *);
#define SZPONT_LD_ABI 1
typedef void (*image_finalizer_t)(uintptr_t, size_t);
typedef struct {
    unsigned version, size;
    void *(*open)(const char *, int, void *);
    void *(*symbol)(void *, const char *, const char *, void *);
    int (*close)(void *);
    int (*address)(const void *, void *);
    int (*iterate)(phdr_callback_t, void *);
    void *(*tls)(size_t, size_t);
    void (*thread_exit)(void);
    void *(*pin)(void *);
    void (*unpin)(void *);
    int linux_stat;
} ld_ops_t;
extern const ld_ops_t *__szpont_ld_ops __attribute__((visibility("hidden")));
tls_tcb_t *__szpont_current_tp(void) __attribute__((visibility("hidden")));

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
