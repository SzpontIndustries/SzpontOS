#ifndef INSTALL_INVENTORY_H
#define INSTALL_INVENTORY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef BLOCK_ROOT
#define BLOCK_ROOT "/sys/class/block"
#endif

typedef struct device {
    char name[32], parent[32], model[41], partuuid[37];
    const char *table, *mode, *mounted;
    uint64_t partition, sector, size, start; /* zero denotes unknown */
    uint64_t generation, write_generation;
    const struct device *disk;
    bool is_partition;
} device_t;

bool install_valid_name(const char *name);
/* Caller frees the single allocation, including all parent links. */
/* A NULL path indicates a rejected device name (never echo untrusted bytes). */
int install_enumerate(device_t **devices, void (*warning)(const char *path));

#ifdef __cplusplus
}
#endif
#endif
