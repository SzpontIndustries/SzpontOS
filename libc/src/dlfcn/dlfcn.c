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

/* x86-64 GNU libgcc's unwind-dw2-fde-dip lookup ABI. The native loader
 * exposes program headers rather than a GNU link_map. */
struct dl_find_object {
    uint64_t flags;
    void *start, *end, *link_map, *eh_frame;
    uint64_t reserved[7];
};

struct unwind_lookup {
    uintptr_t pc;
    struct dl_find_object *result;
};

static int find_unwind_image(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct unwind_lookup *lookup = data;
    uintptr_t low = UINTPTR_MAX, high = 0;
    void *header = NULL;
    int found = 0;
    for (unsigned i = 0; i < info->dlpi_phnum; ++i) {
        const Elf64_Phdr *ph = &info->dlpi_phdr[i];
        uintptr_t start = info->dlpi_addr + ph->p_vaddr;
        if (ph->p_type == PT_GNU_EH_FRAME && ph->p_memsz >= 4) header = (void *)start;
        if (ph->p_type != PT_LOAD || !ph->p_memsz) continue;
        uintptr_t end = start + ph->p_memsz;
        if (start < low) low = start;
        if (end > high) high = end;
        if (lookup->pc >= start && lookup->pc < end) found = 1;
    }
    if (found) *lookup->result = (struct dl_find_object){
        .start = (void *)low, .end = (void *)high, .eh_frame = header,
    };
    return found;
}

int _dl_find_object(void *address, struct dl_find_object *result) {
    struct unwind_lookup lookup = {(uintptr_t)address, result};
    return result && dl_iterate_phdr(find_unwind_image, &lookup) == 1 ? 0 : -1;
}
