#include <stdio.h>
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <string.h>
typedef double (*math_func_t)(double);

static pthread_barrier_t ready;
static void *egl, *main_tls;

static void *check_tls(void *failure) {
    pthread_barrier_wait(&ready);
    if (!egl) return failure;
    void *other = dlsym(egl, "_mesa_glapi_tls_Context");
    return other && other != main_tls ? NULL : failure;
}

static int find_dri(struct dl_phdr_info *info, size_t size, void *base) {
    return size >= sizeof(*info) && info->dlpi_addr == (uintptr_t)base &&
           info->dlpi_phnum && strstr(info->dlpi_name, "kms_swrast_dri.so");
}

int main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;

    printf("[DLTEST] Testing dynamic shared library loading (dlopen/dlsym)...\n");

    void *handle = dlopen("libm.so", RTLD_LAZY);
    if (!handle) {
        printf("[DLTEST] Error opening 'libm.so': %s\n", dlerror());
        return 1;
    }

    printf("[DLTEST] Successfully loaded 'libm.so' at handle %p!\n", handle);
    math_func_t cos_fn = (math_func_t)dlsym(handle, "cos");
    if (cos_fn) {
        printf("[DLTEST] dlsym 'cos' found at %p! cos(0) = %.1f\n", cos_fn, cos_fn(0.0));
    } else {
        printf("[DLTEST] Failed to resolve 'cos': %s\n", dlerror());
    }

    /* A driver needs Xorg's exports. Outside the server its failed load
     * must roll back all dependencies and preserve the startup scope. */
    if (dlopen("/usr/lib/xorg/modules/drivers/modesetting_drv.so", RTLD_NOW | RTLD_GLOBAL) ||
        !dlerror() || dlerror() || dlsym(RTLD_DEFAULT, "drmGetBusid")) return 1;
    dlerror();
    void *libc = dlopen("libc.so", RTLD_NOLOAD | RTLD_NOW);
    void *program = dlopen(NULL, RTLD_NOW);
    if (!libc || !program || !dlsym(libc, "open") || dlsym(libc, "open") != dlsym(RTLD_DEFAULT, "open") ||
        dlsym(program, "open") != dlsym(RTLD_NEXT, "open")) return 1;
    dlclose(program);
    dlclose(libc);
    if (!cos_fn || cos_fn(0) != 1 || dlclose(handle)) return 1;

    pthread_t worker;
    if (pthread_barrier_init(&ready, NULL, 2) || pthread_create(&worker, NULL, check_tls, &ready)) return 1;
    egl = dlopen("libEGL.so.1", RTLD_LAZY);
    if (egl) main_tls = dlvsym(egl, "_mesa_glapi_tls_Context", "libgallium-25.0.5.so");
    pthread_barrier_wait(&ready);
    void *result;
    if (pthread_join(worker, &result) || result || !main_tls) goto failed;
    pthread_barrier_destroy(&ready);
    unsigned (*get_error)(void) = dlsym(egl, "eglGetError");
    if (!get_error || get_error() != 0x3000 /* EGL_SUCCESS */ || dlsym(RTLD_DEFAULT, "eglInitialize")) goto failed;
    dlerror();
    void *global = dlopen("libEGL.so.1", RTLD_NOLOAD | RTLD_GLOBAL | RTLD_NOW);
    if (global != egl || !dlsym(RTLD_DEFAULT, "eglInitialize")) goto failed;
    void *dri = dlopen("/usr/lib/dri/kms_swrast_dri.so", RTLD_NOW);
    if (!dri) goto failed;
    const void **(*extensions)(void) = dlsym(dri, "__driDriverGetExtensions_kms_swrast");
    Dl_info info;
    if (!extensions || !extensions() || !dladdr(extensions, &info)) goto failed;
    printf("[DLTEST] %s in %s\n", info.dli_sname, info.dli_fname);
    if (!dl_iterate_phdr(find_dri, info.dli_fbase)) return 1;
    if (dlclose(dri) || dladdr(extensions, &info) || dlclose(global) || dlclose(egl)) return 1;
    puts("[DLTEST] Dynamic loading test PASSED!");
    return 0;
failed:;
    const char *reason = dlerror();
    printf("[DLTEST] Mesa load failed: %s\n", reason ? reason : "unexpected runtime state");
    return 1;
}
