/* The interpreter owns mappings and lookup order. Preserve the actual call
 * site for RUNPATH, $ORIGIN and RTLD_NEXT, even with tail-call optimization. */
#include <dlfcn.h>
#include <link.h>
#include <string.h>
#include "../pthread/tls.h"

#define CALLER __builtin_return_address(0)

static const ld_ops_t *runtime(void) {
    if (!__szpont_ld_ops) {
        tls_tcb_t *tp = __szpont_current_tp();
        strcpy(tp->dl_error, "program was started without the native interpreter");
        tp->dl_pending = 1;
    }
    return __szpont_ld_ops;
}

char *dlerror(void) {
    tls_tcb_t *tp = __szpont_current_tp();
    if (!tp->dl_pending) return NULL;
    tp->dl_pending = 0;
    return tp->dl_error;
}

void *dlopen(const char *file, int flags) {
    const ld_ops_t *ld = runtime();
    return ld ? ld->open(file, flags, CALLER) : NULL;
}

void *dlsym(void *handle, const char *name) {
    const ld_ops_t *ld = runtime();
    return ld ? ld->symbol(handle, name, NULL, CALLER) : NULL;
}

void *dlvsym(void *handle, const char *name, const char *version) {
    const ld_ops_t *ld = runtime();
    return ld ? ld->symbol(handle, name, version, CALLER) : NULL;
}

int dlclose(void *handle) {
    const ld_ops_t *ld = runtime();
    return ld ? ld->close(handle) : -1;
}

int dladdr(const void *addr, Dl_info *info) {
    const ld_ops_t *ld = runtime();
    return ld ? ld->address(addr, info) : 0;
}

int dl_iterate_phdr(phdr_callback_t callback, void *data) {
    const ld_ops_t *ld = runtime();
    return ld ? ld->iterate(callback, data) : -1;
}
