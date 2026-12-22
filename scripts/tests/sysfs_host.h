/* Host services and VFS attribute checks for production SysFS tests. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#define strdup test_strdup
#include "kernel/src/fs/sysfs.c"
#undef strdup

thread_t *sched_get_current_thread(void) {
    static _Thread_local thread_t self;
    return &self;
}

static size_t live, attempts, fail_at;

void *kzalloc(size_t size) {
    if (++attempts == fail_at) return NULL;
    void *p = calloc(1, size);
    assert(p);
    live++;
    return p;
}

char *test_strdup(const char *s) {
    char *copy = kzalloc(strlen(s) + 1);
    return copy ? strcpy(copy, s) : NULL;
}

void kfree(void *p) {
    if (!p) return;
    assert(live);
    live--;
    free(p);
}

int ksnprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, size, fmt, args);
    va_end(args);
    return n;
}

void klog(log_level_t level, const char *fmt, ...) { (void)level; (void)fmt; }
uint32_t smp_get_cpu_count(void) { return 1; }
pci_device_t *pci_get_device_list(void) { return NULL; }
netif_t *netif_get_list(void) { return NULL; }
bool i915_is_active(void) { return false; }
i915_device_t *i915_get_device(void) { return NULL; }
bool virtio_gpu_is_active(void) { return false; }
pci_device_t *virtio_gpu_get_pci_dev(void) { return NULL; }
int virtio_gpu_get_irq_vector(void) { return 0; }
uint64_t virtio_gpu_get_irq_count(void) { return 0; }
uint64_t virtio_gpu_get_wait_sleeps(void) { return 0; }
uint64_t virtio_gpu_get_present_count(void) { return 0; }

static vfs_node_t *lookup(vfs_node_t *dir, const char *name) {
    assert(dir && dir->flags == VFS_TYPE_DIRECTORY && dir->permissions == 0555);
    return dir->ops->finddir(dir, name);
}

static void attr(vfs_node_t *dir, const char *name, const char *expected) {
    vfs_node_t *file = lookup(dir, name);
    assert(file && file->flags == VFS_TYPE_FILE && file->permissions == 0444);
    char buf[64] = {0};
    assert(file->ops->read(file, 0, sizeof(buf), buf) == (ssize_t)strlen(expected));
    assert(!strcmp(buf, expected));
}
