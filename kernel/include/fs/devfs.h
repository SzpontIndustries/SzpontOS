#ifndef SZPONTOS_FS_DEVFS_H
#define SZPONTOS_FS_DEVFS_H

#include <fs/vfs.h>
#include <drivers/block.h>

void devfs_init(void);
int devfs_register_device(const char *name, vfs_node_t *node);
int devfs_register_device_path(const char *path, vfs_node_t *node);
int devfs_unregister_device(const char *name);
int devfs_unregister_device_path(const char *path);
/* Preparation allocates a detached node owned by the caller. The device is
 * borrowed and must remain stable for the node's lifetime. Discard only
 * unpublished nodes. Publication takes all nodes and clears their slots on
 * success; on error the array and namespace are unchanged.
 * Preparation and disposal need no namespace synchronization. */
int devfs_prepare_block_node(block_device_t *bdev, vfs_node_t **out);
void devfs_discard_block_node(vfs_node_t *node);
int devfs_publish_block_nodes(vfs_node_t **nodes, size_t count);
/* Hold block_namespace_lock continuously from validation through attachment.
 * A non-NULL replace drops only that disk's old children from the directory. */
int devfs_validate_block_nodes_locked(vfs_node_t **nodes, size_t count, const block_device_t *replace);
void devfs_attach_block_nodes_locked(vfs_node_t **nodes, size_t count, const block_device_t *replace);
int devfs_register_block_device(block_device_t *bdev);
int devfs_register_device_in_dir(vfs_node_t *dir, const char *name, vfs_node_t *node);
vfs_ops_t *devfs_find_ops_for_rdev(uint32_t flags, uint32_t rdev);
vfs_node_t *devfs_mkdir(const char *name);

#endif /* SZPONTOS_FS_DEVFS_H */
