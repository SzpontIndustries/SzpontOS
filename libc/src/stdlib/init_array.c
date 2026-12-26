/*
 * init_array.c - ELF .init_array and .fini_array execution & C++ exit handling
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <stddef.h>
#include <stdint.h>

/* Weak symbols provided by the GNU linker script */
extern void (*__preinit_array_start[])(void) __attribute__((weak));
extern void (*__preinit_array_end[])(void) __attribute__((weak));
extern void (*__init_array_start[])(void) __attribute__((weak));
extern void (*__init_array_end[])(void) __attribute__((weak));
extern void (*__fini_array_start[])(void) __attribute__((weak));
extern void (*__fini_array_end[])(void) __attribute__((weak));

/* Exported __dso_handle for C++ static object destruction */
void *__dso_handle __attribute__((weak)) = &__dso_handle;

/* Global array populated by the ELF loader for shared library constructors */
uintptr_t __szpont_so_init_array[64] = {0};
size_t __szpont_so_init_count = 0;
static int legacy_initialized;

/* Run preinit and init arrays (constructors) */
void __libc_init_array(void (*init_start[])(void), void (*init_end[])(void),
                       void (*preinit_start[])(void), void (*preinit_end[])(void)) {
    if (legacy_initialized) return;
    legacy_initialized = 1;
    /* 1. Run shared library constructors */
    for (size_t i = 0; i < __szpont_so_init_count && i < 64; i++) {
        if (__szpont_so_init_array[i]) {
            void (*fn)(void) = (void (*)(void))__szpont_so_init_array[i];
            fn();
        }
    }

    /* 2. Run executable preinit array */
    if ((uintptr_t)preinit_start >= 0x400000 && (uintptr_t)preinit_end >= 0x400000 &&
        preinit_start < preinit_end && (size_t)(preinit_end - preinit_start) < 65536) {
        size_t count = (size_t)(preinit_end - preinit_start);
        for (size_t i = 0; i < count; i++) {
            if (preinit_start[i]) {
                preinit_start[i]();
            }
        }
    } else if (__preinit_array_start && __preinit_array_end && &__preinit_array_start[0] < &__preinit_array_end[0]) {
        size_t count = (size_t)(__preinit_array_end - __preinit_array_start);
        for (size_t i = 0; i < count; i++) {
            if (__preinit_array_start[i]) {
                __preinit_array_start[i]();
            }
        }
    }

    /* 3. Run executable init array */
    if ((uintptr_t)init_start >= 0x400000 && (uintptr_t)init_end >= 0x400000 &&
        init_start < init_end && (size_t)(init_end - init_start) < 65536) {
        size_t count = (size_t)(init_end - init_start);
        for (size_t i = 0; i < count; i++) {
            if (init_start[i]) {
                init_start[i]();
            }
        }
    } else if (__init_array_start && __init_array_end && &__init_array_start[0] < &__init_array_end[0]) {
        size_t count = (size_t)(__init_array_end - __init_array_start);
        for (size_t i = 0; i < count; i++) {
            if (__init_array_start[i]) {
                __init_array_start[i]();
            }
        }
    }
}

/* Run fini array (destructors) in reverse order */
void __libc_fini_array(void) {
    if (!legacy_initialized) return; /* native ld.so owns the entire graph */
    legacy_initialized = 0;
    if (__fini_array_start && __fini_array_end) {
        size_t count = (size_t)(__fini_array_end - __fini_array_start);
        for (size_t i = count; i > 0; i--) {
            if (__fini_array_start[i - 1]) {
                __fini_array_start[i - 1]();
            }
        }
    }
}

/* __cxa_atexit and __cxa_finalize support for C++ destructor registration */
typedef struct cxa_exit_entry {
    void (*destructor)(void *);
    void *arg;
    void *dso;
} cxa_exit_entry_t;

#define MAX_CXA_ENTRIES 512
static cxa_exit_entry_t g_cxa_entries[MAX_CXA_ENTRIES];
static size_t g_cxa_count = 0;
static unsigned char cxa_lock;

static void lock_exits(void) {
    while (__atomic_test_and_set(&cxa_lock, __ATOMIC_ACQUIRE)) __builtin_ia32_pause();
}

int __cxa_atexit(void (*destructor)(void *), void *arg, void *dso) {
    lock_exits();
    if (!destructor || g_cxa_count >= MAX_CXA_ENTRIES) {
        __atomic_clear(&cxa_lock, __ATOMIC_RELEASE);
        return -1;
    }
    g_cxa_entries[g_cxa_count++] = (cxa_exit_entry_t){destructor, arg, dso};
    __atomic_clear(&cxa_lock, __ATOMIC_RELEASE);
    return 0;
}

static void finalize_matching(void *dso, uintptr_t base, size_t span) {
    for (;;) {
        lock_exits();
        cxa_exit_entry_t entry = {0};
        for (size_t i = g_cxa_count; i; --i) {
            cxa_exit_entry_t *e = &g_cxa_entries[i - 1];
            if (!e->destructor || (dso && e->dso != dso)) continue;
            if (span && (uintptr_t)e->dso - base >= span &&
                (uintptr_t)e->destructor - base >= span) continue;
            entry = *e;
            e->destructor = NULL;
            break;
        }
        while (g_cxa_count && !g_cxa_entries[g_cxa_count - 1].destructor) --g_cxa_count;
        __atomic_clear(&cxa_lock, __ATOMIC_RELEASE);
        if (!entry.destructor) return;
        entry.destructor(entry.arg);
    }
}

void __cxa_finalize(void *dso) {
    finalize_matching(dso, 0, 0);
}

/* Freestanding DSOs do not necessarily link crtbegin's fini hook. */
__attribute__((visibility("hidden")))
void __szpont_finalize_image(uintptr_t base, size_t span) {
    finalize_matching(NULL, base, span);
}
