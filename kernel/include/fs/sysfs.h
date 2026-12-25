/*
 * SzpontOS - SysFS (System & Device Virtual Filesystem)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#ifndef SZPONTOS_FS_SYSFS_H
#define SZPONTOS_FS_SYSFS_H

#include <fs/vfs.h>
#include <drivers/block.h>
#include <kernel/types.h>

#define SYSFS_MAX_CHILDREN 64

typedef enum {
    SYSFS_NODE_DIR,
    SYSFS_NODE_STATIC,
    SYSFS_NODE_DYNAMIC,
    SYSFS_NODE_SYMLINK
} sysfs_type_t;

typedef size_t (*sysfs_read_func_t)(char *buf, size_t max_len, void *arg);

typedef struct sysfs_entry {
    char name[48];
    vfs_node_t *node;
} sysfs_entry_t;

typedef struct sysfs_data {
    sysfs_type_t type;
    bool prepared_block;
    char *static_content;
    size_t static_len;
    sysfs_read_func_t dynamic_fn;
    void *arg;
    char symlink_target[128];
    sysfs_entry_t children[SYSFS_MAX_CHILDREN];
    size_t child_count;
} sysfs_data_t;

vfs_node_t *sysfs_init(void);
/* Prepare returns a caller-owned detached tree. The borrowed device must
 * outlive the tree; keep its identity and geometry stable. Discard only
 * unpublished trees. Publish requires /sys/class/block initialized by
 * sysfs_init(), consumes and clears all slots on success, and changes nothing
 * on error. Serialize initialization with all SysFS access
 * (single-threaded boot); after ops initialization, prepare/discard need
 * only exclusive access to the detached trees. */
int sysfs_prepare_block_tree(block_device_t *dev, vfs_node_t **out);
void sysfs_discard_block_tree(vfs_node_t *tree);
int sysfs_publish_block_trees(vfs_node_t **trees, size_t count);
/* Hold block_namespace_lock continuously from validation through attachment.
 * A non-NULL replace drops only that disk's old children from the directory. */
int sysfs_validate_block_trees_locked(vfs_node_t **trees, size_t count, const block_device_t *replace);
void sysfs_attach_block_trees_locked(vfs_node_t **trees, size_t count, const block_device_t *replace);
vfs_node_t *sysfs_create_dir(vfs_node_t *parent, const char *name);
vfs_node_t *sysfs_create_file(vfs_node_t *parent, const char *name, const char *content);
vfs_node_t *sysfs_create_dynamic_file(vfs_node_t *parent, const char *name, sysfs_read_func_t fn, void *arg);
vfs_node_t *sysfs_create_symlink(vfs_node_t *parent, const char *name, const char *target);

#endif /* SZPONTOS_FS_SYSFS_H */
