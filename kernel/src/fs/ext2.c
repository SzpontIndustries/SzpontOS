#include <fs/ext2.h>
#include <fs/bcache.h>
#include <mm/heap.h>
#include <kernel/string.h>
#include <kernel/kprint.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <uapi/linux/szpont_block.h>

#define EIO_ERR       (-5)
#define ENOENT_ERR    (-2)
#define EEXIST_ERR    (-17)
#define ENOTDIR_ERR   (-20)
#define EISDIR_ERR    (-21)
#define EINVAL_ERR    (-22)
#define ENOSPC_ERR    (-28)
#define EROFS_ERR     (-30)
#define EFBIG_ERR     (-27)
#define ENOTEMPTY_ERR (-39)
#define ENOTRECOVERABLE_ERR (-131)
#define EXT2_VALID_FS 1U
#define EXT2_ERROR_FS 2U

_Static_assert(sizeof(ext2_superblock_t) == 1024, "Ext2 superblock layout");
_Static_assert(sizeof(ext2_group_desc_t) == 32, "Ext2 group descriptor layout");
_Static_assert(sizeof(ext2_inode_t) == 128, "Ext2 inode layout");

typedef struct ext2_node_info {
    ext2_fs_t *fs;
    uint32_t ino;
    ext2_inode_t inode;
    vfs_node_t node;
    uint32_t refs;
    struct ext2_node_info *next, *orphan_next;
    /* Protected by the volume guard. Only directories allocate last_name. */
    uint32_t next_index, next_offset, last_ino;
    char last_name[];
} ext2_node_info_t;

static vfs_ops_t g_ext2_file_ops;
static vfs_ops_t g_ext2_dir_ops;
static vfs_ops_t g_ext2_symlink_ops;

/* One sleepable lock per volume orders allocation, directory updates and
 * append. No spinlock is held across buffer waits or hardware I/O. */
static ext2_fs_t *ext2_enter(ext2_fs_t *fs) {
    while (__atomic_exchange_n(&fs->busy, true, __ATOMIC_ACQUIRE)) {
        wait_node_t waiter;
        wait_queue_prepare(&fs->available, &waiter, NULL);
        if (__atomic_load_n(&fs->busy, __ATOMIC_ACQUIRE))
            wait_queue_commit_uninterruptible(&fs->available, &waiter);
        else
            wait_queue_cancel(&fs->available, &waiter);
    }
    return fs;
}

static void ext2_leave(ext2_fs_t **held) {
    __atomic_store_n(&(*held)->busy, false, __ATOMIC_RELEASE);
    wait_queue_wake_one(&(*held)->available);
}

#define EXT2_GUARD(fs) ext2_fs_t *held __attribute__((cleanup(ext2_leave))) = ext2_enter(fs)

/* Classic Linux-layout Ext2 only. The final four bytes of osd2 are
 * reserved here (not UID/GID high, fragments or ACLs). Never claim an
 * existing foreign osd1 or interpret an ext4 checksum as our tag. */
static uint64_t ext2_volume_id(const ext2_superblock_t *sb) {
    if (sb->s_rev_level != 1 || sb->s_creator_os || sb->s_feature_compat ||
        sb->s_feature_incompat != 2 || (sb->s_feature_ro_compat & ~3U)) return 0;
    uint64_t hash = 14695981039346656037ULL;
    uint8_t any = 0, all = 0xff;
    for (size_t i = 0; i < sizeof(sb->s_uuid); i++) {
        any |= sb->s_uuid[i];
        all &= sb->s_uuid[i];
        hash = (hash ^ sb->s_uuid[i]) * 1099511628211ULL;
    }
    /* Keep persistent keys apart from the VFS's small mount serials. */
    return any && all != 0xff ? hash | (1ULL << 63) : 0;
}

static bool ext2_versionable(const ext2_fs_t *fs, const ext2_inode_t *inode) {
    const uint8_t *tag = inode->i_osd2 + 8;
    return fs->volume_id && (!memcmp(tag, "SZV1", 4) ||
           (!inode->i_osd1 && !memcmp(tag, (uint8_t[4]){0}, 4)));
}

static ext2_node_info_t *ext2_cached(ext2_fs_t *fs, uint32_t ino) {
    for (ext2_node_info_t *p = fs->nodes[ino % EXT2_INODE_BUCKETS]; p; p = p->next)
        if (p->ino == ino) return p;
    return NULL;
}

static void ext2_update_node(ext2_node_info_t *info, const ext2_inode_t *inode) {
    /* Directory edits and undo both refresh the cached parent inode. */
    info->next_index = 0;
    info->inode = *inode;
    info->node.length = inode->i_size;
    info->node.uid = inode->i_uid;
    info->node.gid = inode->i_gid;
    info->node.permissions = inode->i_mode & 07777;
    info->node.nlink = inode->i_links_count;
}

static int ext2_reap(ext2_fs_t *fs);

static uint32_t ext2_super_block(const ext2_fs_t *fs) {
    return (uint32_t)(1024 / fs->block_size);
}

static uint32_t ext2_super_offset(const ext2_fs_t *fs) {
    return (uint32_t)(1024 % fs->block_size);
}

static uint32_t ext2_group_first(const ext2_fs_t *fs, uint32_t group) {
    return fs->sb.s_first_data_block + group * fs->sb.s_blocks_per_group;
}

static uint32_t ext2_group_blocks(const ext2_fs_t *fs, uint32_t group) {
    uint32_t first = ext2_group_first(fs, group);
    if (first >= fs->sb.s_blocks_count) return 0;
    return MIN(fs->sb.s_blocks_per_group, fs->sb.s_blocks_count - first);
}

static uint32_t ext2_ptrs(const ext2_fs_t *fs) {
    return (uint32_t)(fs->block_size / sizeof(uint32_t));
}

static uint64_t ext2_tree_capacity(const ext2_fs_t *fs, unsigned depth) {
    uint64_t result = 1;
    for (unsigned i = 0; i < depth; ++i) result *= ext2_ptrs(fs);
    return result;
}

static uint32_t ext2_sectors_per_block(const ext2_fs_t *fs) {
    return (uint32_t)(fs->block_size / 512);
}

static int ext2_sync_super(ext2_fs_t *fs) {
    buffer_t *buf = bread(fs->dev, ext2_super_block(fs), fs->block_size);
    if (!buf) return EIO_ERR;
    memcpy(buf->data + ext2_super_offset(fs), &fs->sb, sizeof(fs->sb));
    buf->dirty = true;
    int rc = bwrite(buf);
    brelse(buf);
    return rc;
}

/* A failed write may have reached part of the device and leaves the modified
 * image in bcache. Keep before-images, including the failed write, in reverse
 * write order. The volume guard keeps other Ext2 operations out until commit
 * or rollback. This is I/O error recovery, not an on-disk journal. */
typedef struct ext2_undo {
    struct ext2_undo *next;
    uint32_t block, ino;
    size_t offset, mirror_size;
    void *mirror;
    uint8_t data[];
} ext2_undo_t;

typedef struct ext2_edit {
    ext2_fs_t *fs;
    ext2_undo_t *undo;
} ext2_edit_t;

static int ext2_save_block(ext2_edit_t *edit, buffer_t *buf, uint32_t ino,
                           size_t offset, void *mirror, size_t mirror_size) {
    if (!edit) return 0;
    size_t size = edit->fs->block_size;
    ext2_undo_t *undo = kmalloc(sizeof(*undo) + size + mirror_size);
    if (!undo) return -12;
    *undo = (ext2_undo_t){edit->undo, buf->block_no, ino, offset, mirror_size, mirror};
    memcpy(undo->data, buf->data, size);
    if (mirror) memcpy(undo->data + size, mirror, mirror_size);
    edit->undo = undo;
    return 0;
}

static void ext2_finish_edit(ext2_edit_t *edit) {
    while (edit->undo) {
        ext2_undo_t *undo = edit->undo;
        edit->undo = undo->next;
        kfree(undo);
    }
}

static void ext2_metadata_fault(ext2_fs_t *fs, int error) {
    fs->readonly = true;
    fs->metadata_error = true;
    fs->sb.s_state = EXT2_ERROR_FS;
    vfs_mutated();
    int rc = ext2_sync_super(fs);
    if (!rc) rc = block_flush(fs->dev);
    klog_error("ext2: %s frozen after metadata error %d (error marker: %d)",
               fs->dev->name, error, rc);
}

static int ext2_abort_edit(ext2_edit_t *edit, int cause) {
    ext2_fs_t *fs = edit->fs;
    int rc = 0;
    for (ext2_undo_t *undo = edit->undo; undo; undo = undo->next) {
        buffer_t *buf = bread(fs->dev, undo->block, fs->block_size);
        if (!buf) { rc = EIO_ERR; break; }
        memcpy(buf->data, undo->data, fs->block_size);
        if (undo->mirror)
            memcpy(undo->mirror, undo->data + fs->block_size, undo->mirror_size);
        ext2_node_info_t *info = undo->ino ? ext2_cached(fs, undo->ino) : NULL;
        if (info) {
            ext2_inode_t inode;
            memcpy(&inode, undo->data + undo->offset, sizeof(inode));
            ext2_update_node(info, &inode);
        }
        rc = bwrite(buf);
        brelse(buf);
        /* In particular, never undo the destination if restoring the source
         * failed, or release storage if detaching a reference failed. */
        if (rc) break;
    }
    if (!rc && edit->undo) rc = block_flush(fs->dev);
    ext2_finish_edit(edit);
    if (!rc) return cause;
    klog_error("ext2: %s rollback failed (%d) after operation error %d", fs->dev->name, rc, cause);
    ext2_metadata_fault(fs, rc);
    return ENOTRECOVERABLE_ERR;
}

static uint32_t ext2_group_desc_block(const ext2_fs_t *fs, uint32_t group) {
    uint32_t first = (fs->block_size == 1024) ? 2 : 1;
    return first + (group * sizeof(ext2_group_desc_t)) / fs->block_size;
}

static uint32_t ext2_group_desc_offset(const ext2_fs_t *fs, uint32_t group) {
    return (group * sizeof(ext2_group_desc_t)) % fs->block_size;
}

static int ext2_edit_group(ext2_fs_t *fs, uint32_t group, const ext2_group_desc_t *value,
                           ext2_edit_t *edit) {
    buffer_t *buf = bread(fs->dev, ext2_group_desc_block(fs, group), fs->block_size);
    if (!buf) return EIO_ERR;
    ext2_group_desc_t *group_desc = &fs->group_descs[group];
    int rc = ext2_save_block(edit, buf, 0, 0, group_desc, sizeof(*group_desc));
    if (rc) { brelse(buf); return rc; }
    *group_desc = *value;
    memcpy(buf->data + ext2_group_desc_offset(fs, group), group_desc, sizeof(*group_desc));
    buf->dirty = true;
    rc = bwrite(buf);
    brelse(buf);
    return rc;
}

static int ext2_sync_group(ext2_fs_t *fs, uint32_t group) {
    return ext2_edit_group(fs, group, &fs->group_descs[group], NULL);
}

static int ext2_alloc_account(ext2_fs_t *fs, uint32_t group, bool inode, ext2_edit_t *edit) {
    ext2_group_desc_t gd = fs->group_descs[group];
    if (inode) gd.bg_free_inodes_count--;
    else gd.bg_free_blocks_count--;
    int rc = ext2_edit_group(fs, group, &gd, edit);
    if (rc) return rc;
    buffer_t *buf = bread(fs->dev, ext2_super_block(fs), fs->block_size);
    if (!buf) return EIO_ERR;
    rc = ext2_save_block(edit, buf, 0, 0, &fs->sb, sizeof(fs->sb));
    if (!rc) {
        if (inode) fs->sb.s_free_inodes_count--;
        else fs->sb.s_free_blocks_count--;
        memcpy(buf->data + ext2_super_offset(fs), &fs->sb, sizeof(fs->sb));
        buf->dirty = true;
        rc = bwrite(buf);
    }
    brelse(buf);
    return rc;
}

static int ext2_read_inode(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *out) {
    if (!fs || !out || ino == 0 || ino > fs->sb.s_inodes_count || !fs->sb.s_inodes_per_group)
        return EINVAL_ERR;
    uint32_t group = (ino - 1) / fs->sb.s_inodes_per_group;
    uint32_t index = (ino - 1) % fs->sb.s_inodes_per_group;
    if (group >= fs->group_count) return EIO_ERR;
    uint32_t block = fs->group_descs[group].bg_inode_table +
                     (index * fs->inode_size) / fs->block_size;
    uint32_t offset = (index * fs->inode_size) % fs->block_size;
    if (offset + sizeof(ext2_inode_t) > fs->block_size) return EIO_ERR;
    buffer_t *buf = bread(fs->dev, block, fs->block_size);
    if (!buf) return EIO_ERR;
    memcpy(out, buf->data + offset, sizeof(*out));
    brelse(buf);
    return 0;
}

static int ext2_store_inode(ext2_fs_t *fs, uint32_t ino, const ext2_inode_t *inode,
                           ext2_edit_t *edit) {
    if (!fs || !inode || fs->readonly) return fs && fs->readonly ? EROFS_ERR : EINVAL_ERR;
    if (ino == 0 || ino > fs->sb.s_inodes_count) return EINVAL_ERR;
    uint32_t group = (ino - 1) / fs->sb.s_inodes_per_group;
    uint32_t index = (ino - 1) % fs->sb.s_inodes_per_group;
    if (group >= fs->group_count) return EIO_ERR;
    uint32_t block = fs->group_descs[group].bg_inode_table +
                     (index * fs->inode_size) / fs->block_size;
    uint32_t offset = (index * fs->inode_size) % fs->block_size;
    if (offset + sizeof(ext2_inode_t) > fs->block_size) return EIO_ERR;
    buffer_t *buf = bread(fs->dev, block, fs->block_size);
    if (!buf) return EIO_ERR;
    int rc = ext2_save_block(edit, buf, ino, offset, NULL, 0);
    if (rc) { brelse(buf); return rc; }
    memcpy(buf->data + offset, inode, sizeof(*inode));
    ext2_node_info_t *info = ext2_cached(fs, ino);
    if (info) ext2_update_node(info, inode);
    buf->dirty = true;
    rc = bwrite(buf);
    brelse(buf);
    return rc;
}

/* Keep the change counter in the same before-image as the mutation.
 * Generation belongs to the allocation, never to a name or a revision. */
static int ext2_edit_inode(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *inode,
                           ext2_edit_t *edit) {
    if (ext2_versionable(fs, inode)) {
        if (inode->i_osd1 == UINT32_MAX) return -75;
        if (!inode->i_generation) inode->i_generation = 1;
        memcpy(inode->i_osd2 + 8, "SZV1", 4);
        inode->i_osd1++;
    }
    return ext2_store_inode(fs, ino, inode, edit);
}

static int ext2_change_inode(ext2_node_info_t *info, ext2_inode_t inode) {
    ext2_edit_t edit = {.fs = info->fs};
    int rc = ext2_edit_inode(info->fs, info->ino, &inode, &edit);
    if (rc) return ext2_abort_edit(&edit, rc);
    ext2_finish_edit(&edit);
    vfs_mutated();
    return 0;
}

static int ext2_version_locked(ext2_fs_t *fs, uint32_t ino, file_version_t *out, bool adopt) {
    if (fs->metadata_error || fs->flush_failed) return EIO_ERR;
    ext2_inode_t inode;
    int rc = ext2_read_inode(fs, ino, &inode);
    if (rc) return rc;
    if (!ext2_versionable(fs, &inode)) return -95;
    if (!inode.i_generation) {
        if (!adopt) return -11;
        if (fs->readonly) return -95;
        /* Adopt a legacy inode without counting observation as a change. */
        ext2_edit_t edit = {.fs = fs};
        inode.i_generation = 1;
        memcpy(inode.i_osd2 + 8, "SZV1", 4);
        rc = ext2_store_inode(fs, ino, &inode, &edit);
        if (!rc) rc = block_flush(fs->dev);
        if (rc) return ext2_abort_edit(&edit, rc);
        ext2_finish_edit(&edit);
    }
    *out = (file_version_t){fs->volume_id, ino, inode.i_generation, inode.i_osd1};
    return 0;
}

static int ext2_version(vfs_node_t *node, file_version_t *out) {
    ext2_node_info_t *info = node->device_data;
    EXT2_GUARD(info->fs);
    return ext2_version_locked(info->fs, info->ino, out, true);
}

static int ext2_matches(ext2_fs_t *fs, uint32_t ino, const file_version_t *expected) {
    file_version_t actual;
    int rc = ext2_version_locked(fs, ino, &actual, false);
    if (rc) return rc;
    return vfs_version_matches(&actual, expected) ? 0 : -11;
}

static int ext2_zero_block(ext2_fs_t *fs, uint32_t block_no) {
    buffer_t *buf = bread(fs->dev, block_no, fs->block_size);
    if (!buf) return EIO_ERR;
    memset(buf->data, 0, fs->block_size);
    buf->dirty = true;
    int rc = bwrite(buf);
    brelse(buf);
    return rc;
}

static int ext2_bitmap_bit(ext2_fs_t *fs, uint32_t bitmap_block, uint32_t bit,
                           bool set, bool *was_set) {
    if (bit >= fs->block_size * 8) return EINVAL_ERR;
    buffer_t *buf = bread(fs->dev, bitmap_block, fs->block_size);
    if (!buf) return EIO_ERR;
    uint8_t *byte = &buf->data[bit >> 3];
    bool old = (*byte & (1U << (bit & 7))) != 0;
    if (was_set) *was_set = old;
    if (set) *byte |= (uint8_t)(1U << (bit & 7));
    else *byte &= (uint8_t)~(1U << (bit & 7));
    int rc = 0;
    if (old != set) {
        buf->dirty = true;
        rc = bwrite(buf);
    }
    brelse(buf);
    return rc;
}

static bool ext2_can_use_reserve(const ext2_superblock_t *sb) {
    process_t *proc = sched_get_current_process();
    if (!proc || !proc->euid || proc->euid == sb->s_def_resuid) return true;
    if (!sb->s_def_resgid) return false;
    if (proc->egid == sb->s_def_resgid) return true;
    for (int i = 0; i < proc->ngroups; ++i)
        if (proc->groups[i] == sb->s_def_resgid) return true;
    return false;
}

static int ext2_alloc_block(ext2_fs_t *fs, uint32_t *out, ext2_edit_t *edit) {
    if (!fs || !out || fs->readonly) return fs && fs->readonly ? EROFS_ERR : EINVAL_ERR;
    /* Writable mounts validate both levels of counters against the bitmaps. */
    if (!fs->sb.s_free_blocks_count || (fs->sb.s_free_blocks_count <= fs->sb.s_r_blocks_count &&
                                      !ext2_can_use_reserve(&fs->sb))) return ENOSPC_ERR;
    for (uint32_t group = 0; group < fs->group_count; ++group) {
        ext2_group_desc_t *gd = &fs->group_descs[group];
        if (!gd->bg_free_blocks_count) continue;
        uint32_t count = ext2_group_blocks(fs, group);
        if (!gd->bg_block_bitmap || gd->bg_free_blocks_count > count) return EIO_ERR;
        buffer_t *buf = bread(fs->dev, gd->bg_block_bitmap, fs->block_size);
        if (!buf) return EIO_ERR;
        uint32_t bit = count;
        for (uint32_t i = 0; i < count; ++i) {
            if (!(buf->data[i >> 3] & (1U << (i & 7)))) {
                bit = i;
                break;
            }
        }
        if (bit == count) {
            brelse(buf);
            return EIO_ERR;
        }
        int rc = ext2_save_block(edit, buf, 0, 0, NULL, 0);
        if (rc) { brelse(buf); return rc; }
        buf->data[bit >> 3] |= (uint8_t)(1U << (bit & 7));
        buf->dirty = true;
        rc = bwrite(buf);
        brelse(buf);
        if (rc) return rc;
        rc = ext2_alloc_account(fs, group, false, edit);
        if (rc) return rc;
        *out = ext2_group_first(fs, group) + bit;
        if (ext2_zero_block(fs, *out)) {
            /* The allocation remains marked; the caller will report I/O error
             * and a later fsck can safely identify the reserved block. */
            return EIO_ERR;
        }
        return 0;
    }
    return EIO_ERR; /* Superblock advertised space but no group did. */
}

static int ext2_free_block(ext2_fs_t *fs, uint32_t block_no) {
    if (!fs || !block_no || fs->readonly) return fs && fs->readonly ? EROFS_ERR : EINVAL_ERR;
    if (block_no < fs->sb.s_first_data_block || block_no >= fs->sb.s_blocks_count)
        return EINVAL_ERR;
    uint32_t group = (block_no - fs->sb.s_first_data_block) / fs->sb.s_blocks_per_group;
    uint32_t bit = (block_no - ext2_group_first(fs, group));
    if (group >= fs->group_count || bit >= ext2_group_blocks(fs, group)) return EINVAL_ERR;
    bool old = false;
    int rc = ext2_bitmap_bit(fs, fs->group_descs[group].bg_block_bitmap, bit, false, &old);
    if (rc || !old) return rc;
    fs->group_descs[group].bg_free_blocks_count++;
    fs->sb.s_free_blocks_count++;
    rc = ext2_sync_group(fs, group);
    if (!rc) rc = ext2_sync_super(fs);
    return rc;
}

static int ext2_alloc_inode(ext2_fs_t *fs, uint16_t mode, uid_t uid, gid_t gid, uint32_t *out,
                            ext2_edit_t *edit) {
    if (!fs || !out || fs->readonly) return fs && fs->readonly ? EROFS_ERR : EINVAL_ERR;
    if (!fs->sb.s_free_inodes_count) return ENOSPC_ERR;
    for (uint32_t group = 0; group < fs->group_count; ++group) {
        ext2_group_desc_t *gd = &fs->group_descs[group];
        if (!gd->bg_free_inodes_count) continue;
        uint32_t count = MIN(fs->sb.s_inodes_per_group,
                             fs->sb.s_inodes_count - group * fs->sb.s_inodes_per_group);
        if (!gd->bg_inode_bitmap || gd->bg_free_inodes_count > count) return EIO_ERR;
        buffer_t *buf = bread(fs->dev, gd->bg_inode_bitmap, fs->block_size);
        if (!buf) return EIO_ERR;
        uint32_t bit = count;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t ino = group * fs->sb.s_inodes_per_group + i + 1;
            if (group == 0 && ino < fs->sb.s_first_ino) continue;
            if (!(buf->data[i >> 3] & (1U << (i & 7)))) {
                bit = i;
                break;
            }
        }
        if (bit == count) {
            brelse(buf);
            return EIO_ERR;
        }
        int rc = ext2_save_block(edit, buf, 0, 0, NULL, 0);
        if (rc) { brelse(buf); return rc; }
        buf->data[bit >> 3] |= (uint8_t)(1U << (bit & 7));
        buf->dirty = true;
        rc = bwrite(buf);
        brelse(buf);
        if (rc) return rc;
        rc = ext2_alloc_account(fs, group, true, edit);
        if (rc) return rc;
        uint32_t ino = group * fs->sb.s_inodes_per_group + bit + 1;
        ext2_inode_t previous;
        rc = ext2_read_inode(fs, ino, &previous);
        if (rc) return rc;
        if (previous.i_generation == UINT32_MAX) return -75;
        ext2_inode_t inode = {.i_generation = previous.i_generation + 1};
        inode.i_mode = mode;
        inode.i_uid = (uint16_t)uid;
        inode.i_gid = (uint16_t)gid;
        inode.i_links_count = 1;
        inode.i_atime = inode.i_mtime = inode.i_ctime = rtc_get_current_epoch();
        if ((mode & EXT2_S_IFMT) == EXT2_S_IFDIR) inode.i_links_count = 2;
        rc = ext2_edit_inode(fs, ino, &inode, edit);
        if (rc) return rc;
        *out = ino;
        return 0;
    }
    return EIO_ERR; /* Superblock advertised inodes but no group did. */
}

static int ext2_free_inode_number(ext2_fs_t *fs, uint32_t ino) {
    if (!fs || !ino || ino > fs->sb.s_inodes_count || fs->readonly) return EINVAL_ERR;
    uint32_t group = (ino - 1) / fs->sb.s_inodes_per_group;
    uint32_t bit = (ino - 1) % fs->sb.s_inodes_per_group;
    bool old = false;
    int rc = ext2_bitmap_bit(fs, fs->group_descs[group].bg_inode_bitmap, bit, false, &old);
    if (rc || !old) return rc;
    fs->group_descs[group].bg_free_inodes_count++;
    fs->sb.s_free_inodes_count++;
    rc = ext2_sync_group(fs, group);
    if (!rc) rc = ext2_sync_super(fs);
    return rc;
}

static int ext2_adjust_dir_count(ext2_fs_t *fs, uint32_t ino, int delta, ext2_edit_t *edit) {
    uint32_t group = (ino - 1) / fs->sb.s_inodes_per_group;
    if (group >= fs->group_count) return EINVAL_ERR;
    ext2_group_desc_t gd = fs->group_descs[group];
    if (delta > 0 ? gd.bg_used_dirs_count == UINT16_MAX : !gd.bg_used_dirs_count) return EIO_ERR;
    gd.bg_used_dirs_count += delta;
    return ext2_edit_group(fs, group, &gd, edit);
}

static int ext2_lookup_block(ext2_fs_t *fs, const ext2_inode_t *inode, uint32_t index,
                             uint32_t *out) {
    uint32_t ppb = ext2_ptrs(fs);
    if (index < 12) {
        *out = inode->i_block[index];
        return 0;
    }
    index -= 12;
    if (index < ppb) {
        if (!inode->i_block[12]) { *out = 0; return 0; }
        buffer_t *buf = bread(fs->dev, inode->i_block[12], fs->block_size);
        if (!buf) return EIO_ERR;
        *out = ((uint32_t *)buf->data)[index];
        brelse(buf);
        return 0;
    }
    index -= ppb;
    uint64_t cap = (uint64_t)ppb * ppb;
    if (index < cap) {
        if (!inode->i_block[13]) { *out = 0; return 0; }
        buffer_t *one = bread(fs->dev, inode->i_block[13], fs->block_size);
        if (!one) return EIO_ERR;
        uint32_t first = ((uint32_t *)one->data)[index / ppb];
        brelse(one);
        if (!first) { *out = 0; return 0; }
        buffer_t *two = bread(fs->dev, first, fs->block_size);
        if (!two) return EIO_ERR;
        *out = ((uint32_t *)two->data)[index % ppb];
        brelse(two);
        return 0;
    }
    return EFBIG_ERR;
}

static int ext2_set_pointer(ext2_fs_t *fs, uint32_t block, uint32_t index, uint32_t value,
                            ext2_edit_t *edit) {
    buffer_t *buf = bread(fs->dev, block, fs->block_size);
    if (!buf) return EIO_ERR;
    int rc = ext2_save_block(edit, buf, 0, 0, NULL, 0);
    if (rc) { brelse(buf); return rc; }
    ((uint32_t *)buf->data)[index] = value;
    buf->dirty = true;
    rc = bwrite(buf);
    brelse(buf);
    return rc;
}

static int ext2_alloc_inode_block(ext2_fs_t *fs, ext2_inode_t *inode, uint32_t index,
                                  uint32_t *out, ext2_edit_t *edit) {
    uint32_t ppb = ext2_ptrs(fs);
    uint32_t block = 0;
    int rc = ext2_lookup_block(fs, inode, index, &block);
    if (rc || block) { if (out) *out = block; return rc; }
    if (index >= 12U + ppb + (uint64_t)ppb * ppb) return EFBIG_ERR;
    if (index < 12) {
        rc = ext2_alloc_block(fs, &block, edit);
        if (!rc) { inode->i_block[index] = block; inode->i_blocks += ext2_sectors_per_block(fs); }
        if (out) *out = block;
        return rc;
    }
    index -= 12;
    bool doubly = index >= ppb;
    if (doubly) index -= ppb;
    uint32_t slot = doubly ? 13 : 12;
    uint32_t root = inode->i_block[slot];
    uint32_t leaf = root;
    if (doubly && root) {
        buffer_t *buf = bread(fs->dev, root, fs->block_size);
        if (!buf) return EIO_ERR;
        leaf = ((uint32_t *)buf->data)[index / ppb];
        brelse(buf);
    }

    /* Keep the missing branch detached until the data block is reserved.
     * Only successfully allocated metadata belongs to this attempt. */
    bool new_root = doubly && !root;
    bool new_leaf = !leaf;
    if (new_root) {
        rc = ext2_alloc_block(fs, &root, edit);
        if (rc) return rc;
    }
    if (new_leaf) {
        rc = ext2_alloc_block(fs, &leaf, edit);
        if (rc) goto free_root;
    }
    rc = ext2_alloc_block(fs, &block, edit);
    if (rc) {
        if (edit) return rc;
        if (new_leaf && ext2_free_block(fs, leaf)) rc = EIO_ERR;
        goto free_root;
    }

    rc = ext2_set_pointer(fs, leaf, index % ppb, block, edit);
    if (rc) return rc;
    if (doubly && new_leaf) {
        rc = ext2_set_pointer(fs, root, index / ppb, leaf, edit);
        if (rc) return rc;
    }
    inode->i_block[slot] = doubly ? root : leaf;
    inode->i_blocks += (1U + new_root + new_leaf) * ext2_sectors_per_block(fs);
    if (out) *out = block;
    return 0;

free_root:
    if (!edit && new_root && ext2_free_block(fs, root)) return EIO_ERR;
    return rc;
}

static int ext2_free_tree(ext2_fs_t *fs, ext2_inode_t *inode, uint32_t block, unsigned depth) {
    if (!block) return 0;
    if (depth) {
        buffer_t *buf = bread(fs->dev, block, fs->block_size);
        if (!buf) return EIO_ERR;
        uint32_t *ptrs = (uint32_t *)buf->data;
        for (uint32_t i = 0; i < ext2_ptrs(fs); ++i) {
            if (ptrs[i]) {
                int rc = ext2_free_tree(fs, inode, ptrs[i], depth - 1);
                if (rc) { brelse(buf); return rc; }
            }
        }
        brelse(buf);
    }
    int rc = ext2_free_block(fs, block);
    if (!rc && inode->i_blocks >= ext2_sectors_per_block(fs))
        inode->i_blocks -= ext2_sectors_per_block(fs);
    return rc;
}

/* Drop the tail of an indirect tree. Returns true when the tree became empty. */
static int ext2_trim_tree(ext2_fs_t *fs, ext2_inode_t *inode, uint32_t *root,
                          unsigned depth, uint64_t start, uint64_t keep, bool *empty) {
    if (!*root) { *empty = true; return 0; }
    buffer_t *buf = bread(fs->dev, *root, fs->block_size);
    if (!buf) return EIO_ERR;
    uint32_t *ptrs = (uint32_t *)buf->data;
    uint64_t child_cap = ext2_tree_capacity(fs, depth - 1);
    bool changed = false;
    for (uint32_t i = 0; i < ext2_ptrs(fs); ++i) {
        if (!ptrs[i]) continue;
        uint64_t child_start = start + (uint64_t)i * child_cap;
        uint64_t child_end = child_start + child_cap;
        if (child_start >= keep) {
            int rc = ext2_free_tree(fs, inode, ptrs[i], depth - 1);
            if (rc) { brelse(buf); return rc; }
            ptrs[i] = 0;
            changed = true;
        } else if (depth > 1 && child_end > keep) {
            bool child_empty = false;
            int rc = ext2_trim_tree(fs, inode, &ptrs[i], depth - 1, child_start, keep, &child_empty);
            if (rc) { brelse(buf); return rc; }
            if (child_empty) { ptrs[i] = 0; changed = true; }
        }
    }
    bool any = false;
    for (uint32_t i = 0; i < ext2_ptrs(fs); ++i) if (ptrs[i]) { any = true; break; }
    int rc = 0;
    if (changed) {
        buf->dirty = true;
        rc = bwrite(buf);
    }
    brelse(buf);
    if (rc) return rc;
    if (!any) {
        rc = ext2_free_block(fs, *root);
        if (!rc && inode->i_blocks >= ext2_sectors_per_block(fs))
            inode->i_blocks -= ext2_sectors_per_block(fs);
        *root = 0;
        *empty = true;
    } else {
        *empty = false;
    }
    return rc;
}

static int ext2_trim_inode(ext2_fs_t *fs, ext2_inode_t *inode, uint32_t new_blocks) {
    uint32_t ppb = ext2_ptrs(fs);
    for (uint32_t i = new_blocks; i < 12; ++i) {
        if (inode->i_block[i]) {
            int rc = ext2_free_block(fs, inode->i_block[i]);
            if (rc) return rc;
            inode->i_block[i] = 0;
            if (inode->i_blocks >= ext2_sectors_per_block(fs)) inode->i_blocks -= ext2_sectors_per_block(fs);
        }
    }
    bool empty = false;
    if (inode->i_block[12]) {
        int rc = ext2_trim_tree(fs, inode, &inode->i_block[12], 1, 12, new_blocks, &empty);
        if (rc) return rc;
    }
    if (inode->i_block[13]) {
        int rc = ext2_trim_tree(fs, inode, &inode->i_block[13], 2, 12 + ppb, new_blocks, &empty);
        if (rc) return rc;
    }
    return 0;
}

static ssize_t ext2_read_locked(ext2_node_info_t *info, off_t offset, size_t size, void *buffer) {
    if ((uint64_t)offset >= info->inode.i_size) return 0;
    if (size > info->inode.i_size - (size_t)offset) size = info->inode.i_size - (size_t)offset;
    size_t done = 0;
    while (done < size) {
        uint32_t index = (uint32_t)(((uint64_t)offset + done) / info->fs->block_size);
        size_t in_block = ((size_t)offset + done) % info->fs->block_size;
        size_t n = MIN(size - done, info->fs->block_size - in_block);
        uint32_t disk_block = 0;
        int rc = ext2_lookup_block(info->fs, &info->inode, index, &disk_block);
        if (rc) return done ? (ssize_t)done : rc;
        if (!disk_block) memset((uint8_t *)buffer + done, 0, n);
        else {
            buffer_t *buf = bread(info->fs->dev, disk_block, info->fs->block_size);
            if (!buf) return done ? (ssize_t)done : EIO_ERR;
            memcpy((uint8_t *)buffer + done, buf->data + in_block, n);
            brelse(buf);
        }
        done += n;
    }
    return (ssize_t)done;
}

static ssize_t ext2_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    if (!node || !buffer || offset < 0) return EINVAL_ERR;
    ext2_node_info_t *info = node->device_data;
    EXT2_GUARD(info->fs);
    return ext2_read_locked(info, offset, size, buffer);
}

static uint64_t ext2_max_size(const ext2_fs_t *fs) {
    uint64_t ppb = ext2_ptrs(fs);
    return MIN((12 + ppb + ppb * ppb) * fs->block_size, (uint64_t)UINT32_MAX);
}

/* Scan block pointers only. A missing root covers its entire subtree.
 * Release the parent before descending so a walk pins at most one buffer. */
static int ext2_find_range(ext2_fs_t *fs, uint32_t root, uint64_t span,
                           uint64_t base, uint64_t limit, uint64_t *index, bool data) {
    if (!root || span == 1) {
        if (!!root == data) return 1;
        *index = base + span;
        return 0;
    }
    uint64_t step = span / ext2_ptrs(fs);
    uint64_t end = MIN(base + span, limit);
    while (*index < end) {
        buffer_t *buf = bread(fs->dev, root, fs->block_size);
        if (!buf) return EIO_ERR;
        const uint32_t *entries = (const uint32_t *)buf->data;
        uint64_t slot = (*index - base) / step;
        uint32_t child = 0;
        for (; *index < end; ++slot) {
            child = entries[slot];
            if (step > 1 && child) break;
            if (!!child == data) { brelse(buf); return 1; }
            *index = base + (slot + 1) * step;
        }
        brelse(buf);
        if (*index >= end) break;
        int rc = ext2_find_range(fs, child, step, base + slot * step, end, index, data);
        if (rc) return rc;
    }
    return 0;
}

static off_t ext2_seek_range(vfs_node_t *node, off_t offset, bool data) {
    ext2_node_info_t *info = node->device_data;
    ext2_fs_t *fs = info->fs;
    EXT2_GUARD(fs);
    uint64_t size = info->inode.i_size;
    if (offset < 0) return EINVAL_ERR;
    if ((uint64_t)offset >= size) return -6; /* ENXIO */
    uint64_t index = offset / fs->block_size, limit = DIV_ROUND_UP(size, fs->block_size);
    uint64_t base = 0, span = 1;
    for (unsigned i = 0; i < 15 && index < limit; ++i) {
        if (i >= 12) span *= ext2_ptrs(fs);
        if (index < base + span) {
            int rc = ext2_find_range(fs, info->inode.i_block[i], span, base, limit, &index, data);
            if (rc < 0) return rc;
            if (rc) return MAX(offset, (off_t)(index * fs->block_size));
        }
        base += span;
    }
    return data ? -6 : (off_t)size; /* EOF is an implicit hole. */
}

/* Data writes and block reclamation cannot be rolled back by inode undo.
 * Reserve the revision before dirtying data, then publish the final layout
 * without incrementing again. Never certify a partially committed layout. */
static int ext2_finish_data_change(ext2_node_info_t *info, int rc) {
    if (!rc) rc = ext2_store_inode(info->fs, info->ino, &info->inode, NULL);
    if (rc) ext2_metadata_fault(info->fs, rc);
    return rc;
}

static ssize_t ext2_write_locked(ext2_node_info_t *info, off_t offset, size_t size, const void *buffer) {
    if (info->fs->readonly) return EROFS_ERR;
    if (!size) return 0;
    uint64_t limit = ext2_max_size(info->fs);
    if ((uint64_t)offset >= limit) return EFBIG_ERR;
    size = MIN(size, limit - offset);
    int rc = ext2_reap(info->fs);
    if (rc) return rc;
    /* Keep the reservation and first allocation reversible until a byte
     * can actually be written. Later failures publish a short write. */
    ext2_edit_t edit = {.fs = info->fs};
    ext2_inode_t inode = info->inode;
    inode.i_mtime = inode.i_ctime = rtc_get_current_epoch();
    rc = ext2_edit_inode(info->fs, info->ino, &inode, &edit);
    if (rc) return ext2_abort_edit(&edit, rc);
    uint32_t old_blocks = info->inode.i_blocks;
    size_t done = 0;
    while (done < size) {
        uint64_t absolute = (uint64_t)offset + done;
        uint32_t index = (uint32_t)(absolute / info->fs->block_size);
        size_t in_block = absolute % info->fs->block_size;
        size_t n = MIN(size - done, info->fs->block_size - in_block);
        uint32_t disk_block = 0;
        rc = ext2_alloc_inode_block(info->fs, &info->inode, index, &disk_block, done ? NULL : &edit);
        if (rc) break;
        buffer_t *buf = bread(info->fs->dev, disk_block, info->fs->block_size);
        if (!buf) { rc = EIO_ERR; break; }
        if (!done) {
            ext2_finish_edit(&edit);
            vfs_mutated();
        }
        memcpy(buf->data + in_block, (const uint8_t *)buffer + done, n);
        buf->dirty = true;
        brelse(buf);
        done += n;
    }
    /* A short write must still publish its allocated blocks and exact size. */
    if (!done) return ext2_abort_edit(&edit, rc);
    if ((uint64_t)offset + done > info->inode.i_size || old_blocks != info->inode.i_blocks) {
        info->inode.i_size = MAX(info->inode.i_size, (uint64_t)offset + done);
        int inode_rc = ext2_finish_data_change(info, 0);
        if (inode_rc) return inode_rc;
    }
    return rc == EIO_ERR ? rc : (ssize_t)done;
}

static ssize_t ext2_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    if (!node || !buffer || offset < 0) return EINVAL_ERR;
    ext2_node_info_t *info = node->device_data;
    EXT2_GUARD(info->fs);
    return ext2_write_locked(info, offset, size, buffer);
}

static ssize_t ext2_append(vfs_node_t *node, size_t size, const void *buffer, off_t *end) {
    ext2_node_info_t *info = node ? node->device_data : NULL;
    if (!info || !buffer) return EINVAL_ERR;
    EXT2_GUARD(info->fs);
    ssize_t rc = ext2_write_locked(info, info->inode.i_size, size, buffer);
    if (rc > 0 && end) *end = info->inode.i_size;
    return rc;
}

static int ext2_truncate(vfs_node_t *node, off_t length) {
    if (!node || length < 0) return EINVAL_ERR;
    ext2_node_info_t *info = node->device_data;
    if (!info || info->fs->readonly) return EROFS_ERR;
    if ((uint64_t)length > ext2_max_size(info->fs)) return EFBIG_ERR;
    EXT2_GUARD(info->fs);
    if (info->fs->readonly) return EROFS_ERR;
    uint32_t old_size = info->inode.i_size;
    uint32_t new_size = (uint32_t)length;
    if (old_size == new_size) return 0;
    /* Trimming can already have released blocks when a later I/O fails. */
    ext2_inode_t inode = info->inode;
    inode.i_mtime = inode.i_ctime = rtc_get_current_epoch();
    if (new_size > old_size) {
        inode.i_size = new_size;
        return ext2_change_inode(info, inode);
    }
    int rc = ext2_change_inode(info, inode);
    if (rc) return rc;
    uint32_t old_blocks = DIV_ROUND_UP(old_size, info->fs->block_size);
    uint32_t new_blocks = DIV_ROUND_UP(new_size, info->fs->block_size);
    if (new_blocks < old_blocks) {
        rc = ext2_trim_inode(info->fs, &info->inode, new_blocks);
        if (rc) return ext2_finish_data_change(info, rc);
    }
    if (new_size < old_size && new_size && (new_size % info->fs->block_size)) {
        uint32_t block = 0;
        int lookup = ext2_lookup_block(info->fs, &info->inode, new_blocks - 1, &block);
        if (lookup) return ext2_finish_data_change(info, lookup);
        if (block) {
            buffer_t *buf = bread(info->fs->dev, block, info->fs->block_size);
            if (!buf) return ext2_finish_data_change(info, EIO_ERR);
            memset(buf->data + (new_size % info->fs->block_size), 0,
                   info->fs->block_size - (new_size % info->fs->block_size));
            buf->dirty = true;
            rc = bwrite(buf);
            brelse(buf);
            if (rc) return ext2_finish_data_change(info, rc);
        }
    }
    info->inode.i_size = new_size;
    return ext2_finish_data_change(info, 0);
}

static int ext2_readdir_checked(vfs_node_t *node, uint32_t wanted, vfs_dirent_t **result) {
    *result = NULL;
    ext2_node_info_t *info = node ? node->device_data : NULL;
    if (!info) return EIO_ERR;
    EXT2_GUARD(info->fs);
    vfs_dirent_t *out = &sched_get_current_thread()->dirent;
    /* getdents uses live-entry ordinals, not byte offsets. Resume only
     * when this reader asks for the exact successor of the last record. */
    uint32_t current = 0, start = 0;
    if (wanted && wanted == info->next_index) {
        current = wanted;
        start = info->next_offset;
    }
    uint32_t size = info->fs->block_size;
    for (uint32_t index = start / size; (uint64_t)index * size < info->inode.i_size; ++index) {
        uint32_t disk = 0;
        if (ext2_lookup_block(info->fs, &info->inode, index, &disk) || !disk) return EIO_ERR;
        buffer_t *buf = bread(info->fs->dev, disk, info->fs->block_size);
        if (!buf) return EIO_ERR;
        uint32_t off = start % size;
        start = 0;
        while (off + 8 <= info->fs->block_size && off < info->inode.i_size - index * info->fs->block_size) {
            ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(buf->data + off);
            if (entry->rec_len < 8 || (entry->rec_len & 3) || entry->rec_len > info->fs->block_size - off ||
                entry->name_len > entry->rec_len - 8) { brelse(buf); return EIO_ERR; }
            if (entry->inode && current++ == wanted) {
                if (!entry->name_len || entry->name_len >= sizeof(out->name)) { brelse(buf); return -36; }
                for (unsigned j = 0; j < entry->name_len; ++j)
                    if (!entry->name[j] || entry->name[j] == '/') { brelse(buf); return EIO_ERR; }
                memset(out, 0, sizeof(*out));
                size_t n = MIN((size_t)entry->name_len, sizeof(out->name) - 1);
                memcpy(out->name, entry->name, n);
                out->inode = entry->inode;
                info->next_index = current;
                info->next_offset = index * size + off + entry->rec_len;
                info->last_ino = entry->inode;
                memcpy(info->last_name, out->name, n + 1);
                out->type = entry->file_type == EXT2_FT_DIR ? VFS_TYPE_DIRECTORY :
                           entry->file_type == EXT2_FT_SYMLINK ? VFS_TYPE_SYMLINK : VFS_TYPE_FILE;
                brelse(buf);
                *result = out;
                return 0;
            }
            off += entry->rec_len;
        }
        brelse(buf);
        if (off != info->fs->block_size) return EIO_ERR;
    }
    return 0;
}

static vfs_dirent_t *ext2_readdir(vfs_node_t *node, uint32_t index) {
    vfs_dirent_t *entry;
    return ext2_readdir_checked(node, index, &entry) ? NULL : entry;
}

static vfs_node_t *ext2_get_node_from(ext2_fs_t *fs, uint32_t ino, const ext2_inode_t *known) {
    ext2_node_info_t **slot = &fs->nodes[ino % EXT2_INODE_BUCKETS];
    while (*slot) {
        ext2_node_info_t *p = *slot;
        if (p->ino == ino) return &p->node;
        /* Drop unused clean cache entries on a bucket miss. Orphans are
         * released separately because their blocks still belong to them. */
        if (p->ino != EXT2_ROOT_INO && p->node.nlink && !__atomic_load_n(&p->refs, __ATOMIC_ACQUIRE)) {
            *slot = p->next;
            kfree(p);
        } else slot = &p->next;
    }
    ext2_inode_t inode;
    if (known) inode = *known;
    else if (ext2_read_inode(fs, ino, &inode)) return NULL;
    if (!inode.i_links_count) return NULL;
    bool directory = (inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    ext2_node_info_t *info = kzalloc(sizeof(*info) + (directory ? EXT2_NAME_LEN + 1 : 0));
    if (!info) return NULL;
    vfs_node_t *node = &info->node;
    info->fs = fs;
    info->ino = ino;
    ext2_update_node(info, &inode);
    /* Names live in directory records. Hard links share this one VFS node. */
    ksnprintf(node->name, sizeof(node->name), "ext2:%u", ino);
    node->flags = (inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR ? VFS_TYPE_DIRECTORY :
                  (inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK ? VFS_TYPE_SYMLINK :
                  (inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFCHR ? VFS_TYPE_CHARDEVICE :
                  (inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFBLK ? VFS_TYPE_BLOCKDEVICE : VFS_TYPE_FILE;
    node->inode = ino;
    node->device_data = info;
    if (node->flags == VFS_TYPE_DIRECTORY) node->ops = &g_ext2_dir_ops;
    else if (node->flags == VFS_TYPE_SYMLINK) node->ops = &g_ext2_symlink_ops;
    else node->ops = &g_ext2_file_ops;
    *slot = info;
    return node;
}

static vfs_node_t *ext2_get_node(ext2_fs_t *fs, uint32_t ino) {
    return ext2_get_node_from(fs, ino, NULL);
}

static uint16_t ext2_dir_need(size_t len) {
    return (uint16_t)((8 + len + 3) & ~3U);
}

/* Prepare directory records off-cache. In particular, two names in the same
 * block must share an image, even when insertion splits the record directly
 * preceding the source. Only the final write enters the undo chain. */
typedef struct {
    uint32_t block;
    uint8_t *data;
} ext2_dir_image_t;

static int ext2_copy_dir_block(ext2_fs_t *fs, buffer_t *buf, ext2_dir_image_t *image) {
    image->data = kmalloc(fs->block_size);
    if (!image->data) return -12;
    image->block = buf->block_no;
    memcpy(image->data, buf->data, fs->block_size);
    return 0;
}

static int ext2_write_dir_block(ext2_edit_t *edit, const ext2_dir_image_t *image) {
    ext2_fs_t *fs = edit->fs;
    buffer_t *buf = bread(fs->dev, image->block, fs->block_size);
    if (!buf) return EIO_ERR;
    int rc = ext2_save_block(edit, buf, 0, 0, NULL, 0);
    if (!rc) {
        memcpy(buf->data, image->data, fs->block_size);
        buf->dirty = true;
        rc = bwrite(buf);
    }
    brelse(buf);
    return rc;
}

static int ext2_prepare_add(ext2_fs_t *fs, ext2_inode_t *dir, uint32_t ino,
                            uint8_t type, const char *name, ext2_edit_t *edit,
                            ext2_dir_image_t *image) {
    size_t len = strlen(name);
    if (!len || len > EXT2_NAME_LEN) return EINVAL_ERR;
    uint16_t need = ext2_dir_need(len);
    if (dir->i_size % fs->block_size) return EIO_ERR;
    uint32_t blocks = dir->i_size / fs->block_size;
    for (uint32_t index = 0; index < blocks; ++index) {
        uint32_t disk = 0;
        if (ext2_lookup_block(fs, dir, index, &disk) || !disk) return EIO_ERR;
        buffer_t *buf = bread(fs->dev, disk, fs->block_size);
        if (!buf) return EIO_ERR;
        uint32_t off = 0;
        while (off + 8 <= fs->block_size) {
            ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(buf->data + off);
            if (entry->rec_len < 8 || (entry->rec_len & 3) || entry->rec_len > fs->block_size - off ||
                entry->name_len > entry->rec_len - 8) { brelse(buf); return EIO_ERR; }
            uint16_t ideal = ext2_dir_need(entry->name_len);
            if ((!entry->inode && entry->rec_len >= need) ||
                (entry->inode && entry->rec_len >= ideal + need)) {
                int rc = ext2_copy_dir_block(fs, buf, image);
                brelse(buf);
                if (rc) return rc;
                entry = (ext2_dir_entry_t *)(image->data + off);
                uint16_t available = entry->rec_len;
                if (entry->inode) {
                    entry->rec_len = ideal;
                    ext2_dir_entry_t *next = (ext2_dir_entry_t *)((uint8_t *)entry + ideal);
                    next->rec_len = available - ideal;
                    entry = next;
                }
                uint16_t slot_len = entry->rec_len;
                memset(entry, 0, slot_len);
                entry->inode = ino;
                entry->rec_len = slot_len;
                entry->name_len = (uint8_t)len;
                entry->file_type = type;
                memcpy(entry->name, name, len);
                dir->i_mtime = dir->i_ctime = rtc_get_current_epoch();
                return 0;
            }
            off += entry->rec_len;
            if (off == fs->block_size) break;
        }
        brelse(buf);
        if (off != fs->block_size) return EIO_ERR;
    }
    uint32_t index = blocks;
    if ((index + 1ULL) * fs->block_size > UINT32_MAX) return EFBIG_ERR;
    uint32_t disk = 0;
    int rc = ext2_alloc_inode_block(fs, dir, index, &disk, edit);
    if (rc) return rc;
    image->block = disk;
    image->data = kzalloc(fs->block_size);
    if (!image->data) return -12;
    ext2_dir_entry_t *entry = (ext2_dir_entry_t *)image->data;
    entry->inode = ino;
    entry->rec_len = fs->block_size;
    entry->name_len = (uint8_t)len;
    entry->file_type = type;
    memcpy(entry->name, name, len);
    dir->i_size += fs->block_size;
    dir->i_mtime = dir->i_ctime = rtc_get_current_epoch();
    return 0;
}

static int ext2_add_dir_entry(ext2_fs_t *fs, ext2_inode_t *dir, uint32_t ino,
                              uint8_t type, const char *name, ext2_edit_t *edit) {
    ext2_dir_image_t image = {0};
    int rc = ext2_prepare_add(fs, dir, ino, type, name, edit, &image);
    if (!rc) rc = ext2_write_dir_block(edit, &image);
    kfree(image.data);
    return rc;
}

typedef struct {
    uint32_t block, offset;
    uint16_t length;
} ext2_slot_t;

static int ext2_find_entry(ext2_fs_t *fs, const ext2_inode_t *dir, const char *name,
                           uint32_t *out_ino, uint8_t *out_type, ext2_slot_t *slot) {
    size_t want = strlen(name);
    if (!dir->i_size || dir->i_size % fs->block_size) return EIO_ERR;
    uint32_t blocks = dir->i_size / fs->block_size;
    for (uint32_t index = 0; index < blocks; ++index) {
        uint32_t disk = 0;
        if (ext2_lookup_block(fs, dir, index, &disk) || !disk) return EIO_ERR;
        buffer_t *buf = bread(fs->dev, disk, fs->block_size);
        if (!buf) return EIO_ERR;
        uint32_t off = 0;
        while (off + 8 <= fs->block_size) {
            ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(buf->data + off);
            if (entry->rec_len < 8 || (entry->rec_len & 3) || entry->rec_len > fs->block_size - off ||
                entry->name_len > entry->rec_len - 8) { brelse(buf); return EIO_ERR; }
            if (entry->inode && entry->name_len == want && !strncmp(entry->name, name, want)) {
                if (out_ino) *out_ino = entry->inode;
                if (out_type) *out_type = entry->file_type;
                if (slot) *slot = (ext2_slot_t){disk, off, entry->rec_len};
                brelse(buf);
                return 0;
            }
            off += entry->rec_len;
            if (off == fs->block_size) break;
        }
        brelse(buf);
        if (off != fs->block_size) return EIO_ERR;
    }
    return ENOENT_ERR;
}

static vfs_node_t *ext2_finddir_checked(vfs_node_t *node, const char *name, int *error) {
    ext2_node_info_t *info = node ? node->device_data : NULL;
    if (!info || !name) { *error = EINVAL_ERR; return NULL; }
    EXT2_GUARD(info->fs);
    /* lstat and version queries usually follow readdir for the same name. */
    uint32_t child = info->last_ino;
    if (!info->next_index || strcmp(info->last_name, name)) {
        int rc = ext2_find_entry(info->fs, &info->inode, name, &child, NULL, NULL);
        if (rc) { *error = rc; return NULL; }
    }
    vfs_node_t *found = ext2_get_node(info->fs, child);
    if (!found || vfs_pin_lookup(found)) { *error = EIO_ERR; return NULL; }
    return found;
}

static vfs_node_t *ext2_finddir(vfs_node_t *node, const char *name) {
    int error;
    return ext2_finddir_checked(node, name, &error);
}

static int ext2_load_dir_block(ext2_fs_t *fs, ext2_slot_t slot, ext2_dir_image_t *image) {
    buffer_t *buf = bread(fs->dev, slot.block, fs->block_size);
    if (!buf) return EIO_ERR;
    int rc = ext2_copy_dir_block(fs, buf, image);
    brelse(buf);
    return rc;
}

static int ext2_detach_entry(ext2_dir_image_t *image, ext2_slot_t slot, uint32_t ino) {
    ext2_dir_entry_t *prev = NULL;
    for (uint32_t off = 0; off < slot.offset; off += prev->rec_len) {
        prev = (ext2_dir_entry_t *)(image->data + off);
        if (prev->rec_len < 8 || prev->rec_len > slot.offset - off) return EIO_ERR;
    }
    ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(image->data + slot.offset);
    if (entry->inode != ino || entry->rec_len != slot.length) return EIO_ERR;
    if (prev) {
        prev->rec_len += entry->rec_len;
    } else {
        entry->inode = 0;
        entry->name_len = 0;
        entry->file_type = EXT2_FT_UNKNOWN;
    }
    return 0;
}

static int ext2_free_inode_data(ext2_fs_t *fs, ext2_inode_t *inode) {
    if ((inode->i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK && !inode->i_blocks) return 0;
    if (inode->i_block[14] || inode->i_file_acl) return EFBIG_ERR;
    for (uint32_t i = 0; i < 12; ++i) {
        if (!inode->i_block[i]) continue;
        int rc = ext2_free_block(fs, inode->i_block[i]);
        if (rc) return rc;
        inode->i_block[i] = 0;
    }
    if (inode->i_block[12]) {
        int rc = ext2_free_tree(fs, inode, inode->i_block[12], 1);
        if (rc) return rc;
        inode->i_block[12] = 0;
    }
    if (inode->i_block[13]) {
        int rc = ext2_free_tree(fs, inode, inode->i_block[13], 2);
        if (rc) return rc;
        inode->i_block[13] = 0;
    }
    inode->i_blocks = 0;
    return 0;
}

static void ext2_forget_node(ext2_fs_t *fs, ext2_node_info_t *info) {
    if (!info) return;
    ext2_node_info_t **bucket = &fs->nodes[info->ino % EXT2_INODE_BUCKETS];
    while (*bucket != info) bucket = &(*bucket)->next;
    *bucket = info->next;
    kfree(info);
}

/* fd_release may run during process teardown. It only drops a reference.
 * Do the potentially blocking last-unlink work on the next mutation or sync. */
static int ext2_reap(ext2_fs_t *fs) {
    if (fs->metadata_error) return ENOTRECOVERABLE_ERR;
    ext2_node_info_t **link = &fs->orphans;
    while (*link) {
        ext2_node_info_t *p = *link;
        if (__atomic_load_n(&p->refs, __ATOMIC_ACQUIRE)) {
            link = &p->orphan_next;
            continue;
        }
        /* Remove all disk references before freeing storage. Never resume a
         * partial free: an indirect block may already have been released. */
        ext2_inode_t data = p->inode, empty = {.i_generation = data.i_generation};
        int rc = ext2_store_inode(fs, p->ino, &empty, NULL);
        if (!rc) rc = block_flush(fs->dev);
        if (!rc) rc = ext2_free_inode_data(fs, &data);
        if (!rc) rc = ext2_free_inode_number(fs, p->ino);
        if (rc) {
            ext2_metadata_fault(fs, rc);
            return ENOTRECOVERABLE_ERR;
        }
        *link = p->orphan_next;
        ext2_forget_node(fs, p);
    }
    return 0;
}

static void ext2_commit_unlink(ext2_fs_t *fs, uint32_t ino) {
    ext2_node_info_t *p = ext2_cached(fs, ino);
    if (p && !p->inode.i_links_count) {
        p->orphan_next = fs->orphans;
        fs->orphans = p;
    }
}

static int ext2_can_add(ext2_node_info_t *parent, const char *name) {
    if (parent->fs->readonly) return EROFS_ERR;
    if (!parent->inode.i_links_count) return ENOENT_ERR;
    int rc = ext2_find_entry(parent->fs, &parent->inode, name, NULL, NULL, NULL);
    if (!rc) return EEXIST_ERR;
    if (rc != ENOENT_ERR) return rc;
    return ext2_reap(parent->fs);
}

static int ext2_create_entry(ext2_node_info_t *p, const char *name, uint16_t mode,
                             const char *target, file_version_t *out_version, vfs_node_t **out_node) {
    ext2_fs_t *fs = p->fs;
    if (out_node) *out_node = NULL;
    int rc = ext2_can_add(p, name);
    if (rc) return rc;
    if (!strlen(name) || strlen(name) > EXT2_NAME_LEN) return EINVAL_ERR;
    bool directory = (mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    if (directory && p->inode.i_links_count == UINT16_MAX) return -31;
    size_t len = target ? strlen(target) : 0;
    if (target && (!len || len >= fs->block_size)) return EINVAL_ERR;
    process_t *proc = sched_get_current_process();
    uint32_t ino = 0;
    ext2_edit_t edit = {.fs = fs};
    ext2_inode_t inode, parent = p->inode;
    vfs_node_t *node = NULL;
    file_version_t version;

    /* Prepare the child, including any allocation for its contents. */
    rc = ext2_alloc_inode(fs, mode, proc ? proc->euid : 0, proc ? proc->egid : 0, &ino, &edit);
    if (rc) goto abort;
    if (directory || target) {
        rc = ext2_read_inode(fs, ino, &inode);
        if (rc) goto abort;
        if (directory) {
            rc = ext2_add_dir_entry(fs, &inode, ino, EXT2_FT_DIR, ".", &edit);
            if (!rc) rc = ext2_add_dir_entry(fs, &inode, p->ino, EXT2_FT_DIR, "..", &edit);
        } else if (len <= sizeof(inode.i_block)) {
            memcpy(inode.i_block, target, len);
        } else {
            uint32_t disk;
            rc = ext2_alloc_inode_block(fs, &inode, 0, &disk, &edit);
            if (rc) goto abort;
            buffer_t *buf = bread(fs->dev, disk, fs->block_size);
            if (!buf) { rc = EIO_ERR; goto abort; }
            memcpy(buf->data, target, len);
            buf->dirty = true;
            rc = bwrite(buf);
            brelse(buf);
        }
        if (target) inode.i_size = len;
        if (!rc) rc = ext2_edit_inode(fs, ino, &inode, &edit);
        if (!rc && directory) rc = ext2_adjust_dir_count(fs, ino, 1, &edit);
        if (rc) goto abort;
    }
    if (out_version && (rc = ext2_version_locked(fs, ino, &version, false))) goto abort;

    /* Publish the name and any parent growth as one reversible edit. */
    uint8_t type = directory ? EXT2_FT_DIR : target ? EXT2_FT_SYMLINK : EXT2_FT_REG_FILE;
    rc = ext2_add_dir_entry(fs, &parent, ino, type, name, &edit);
    if (directory) parent.i_links_count++;
    if (!rc) rc = ext2_edit_inode(fs, p->ino, &parent, &edit);
    if (rc) goto abort;
    if (out_node) {
        node = ext2_get_node(fs, ino);
        rc = node ? vfs_pin_lookup(node) : -12;
        if (rc) goto abort;
        *out_node = node;
    }
    if (out_version) *out_version = version;
    ext2_finish_edit(&edit);
    vfs_mutated();
    return 0;

abort:
    rc = ext2_abort_edit(&edit, rc);
    if (!fs->metadata_error && ino) {
        if (node) ext2_forget_node(fs, node->device_data);
    }
    return rc;
}

static int ext2_create_pinned(vfs_node_t *parent, const char *name, mode_t mode, vfs_node_t **out) {
    ext2_node_info_t *p = parent ? parent->device_data : NULL;
    if (!p || parent->flags != VFS_TYPE_DIRECTORY) return ENOTDIR_ERR;
    EXT2_GUARD(p->fs);
    return ext2_create_entry(p, name, EXT2_S_IFREG | (mode & 07777), NULL, NULL, out);
}

static int ext2_dir_create(vfs_node_t *parent, const char *name, mode_t mode) {
    return ext2_create_pinned(parent, name, mode, NULL);
}

static int ext2_mkdir_version(vfs_node_t *parent, const char *name, mode_t mode, file_version_t *out) {
    ext2_node_info_t *p = parent ? parent->device_data : NULL;
    if (!p || parent->flags != VFS_TYPE_DIRECTORY) return ENOTDIR_ERR;
    EXT2_GUARD(p->fs);
    return ext2_create_entry(p, name, EXT2_S_IFDIR | (mode & 07777), NULL, out, NULL);
}

static int ext2_check_empty(ext2_fs_t *fs, const ext2_inode_t *inode, uint32_t ino, uint32_t parent) {
    if (!inode->i_size || inode->i_size % fs->block_size) return EIO_ERR;
    uint32_t blocks = inode->i_size / fs->block_size;
    bool dot = false, dotdot = false;
    for (uint32_t i = 0; i < blocks; ++i) {
        uint32_t disk = 0;
        int rc = ext2_lookup_block(fs, inode, i, &disk);
        if (rc || !disk) return rc ? rc : EIO_ERR;
        buffer_t *buf = bread(fs->dev, disk, fs->block_size);
        if (!buf) return EIO_ERR;
        uint32_t off = 0;
        while (off + 8 <= fs->block_size) {
            ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(buf->data + off);
            if (entry->rec_len < 8 || (entry->rec_len & 3) || entry->rec_len > fs->block_size - off ||
                entry->name_len > entry->rec_len - 8) { brelse(buf); return EIO_ERR; }
            if (entry->inode) {
                if (entry->name_len == 1 && entry->name[0] == '.') {
                    if (dot || entry->inode != ino) rc = EIO_ERR;
                    dot = true;
                } else if (entry->name_len == 2 && !memcmp(entry->name, "..", 2)) {
                    if (dotdot || entry->inode != parent) rc = EIO_ERR;
                    dotdot = true;
                } else rc = entry->name_len ? ENOTEMPTY_ERR : EIO_ERR;
                if (rc) { brelse(buf); return rc; }
            }
            off += entry->rec_len;
            if (off == fs->block_size) break;
        }
        brelse(buf);
        if (off != fs->block_size) return EIO_ERR;
    }
    return dot && dotdot ? 0 : EIO_ERR;
}

static int ext2_prepare_unlink(ext2_node_info_t *parent, uint32_t ino, ext2_inode_t *inode, bool directory) {
    if (directory) {
        int rc = ext2_check_empty(parent->fs, inode, ino, parent->ino);
        if (rc) return rc;
        if (parent->inode.i_links_count <= 2) return EIO_ERR;
    }
    if (!inode->i_links_count || (directory && inode->i_links_count != 2)) return EIO_ERR;
    /* Reserve the orphan holder before touching the namespace. It is also
     * the shared node for descriptors already open on the victim. */
    if ((directory || inode->i_links_count == 1) && !ext2_get_node_from(parent->fs, ino, inode)) return -12;
    inode->i_links_count = directory ? 0 : inode->i_links_count - 1;
    inode->i_ctime = rtc_get_current_epoch();
    return 0;
}

static int ext2_unlink_locked(ext2_node_info_t *p, ext2_slot_t slot, uint32_t ino,
                              ext2_inode_t inode, bool directory) {
    ext2_fs_t *fs = p->fs;
    int rc = ext2_prepare_unlink(p, ino, &inode, directory);
    if (rc) return rc;
    ext2_dir_image_t image = {0};
    rc = ext2_load_dir_block(fs, slot, &image);
    if (rc) return rc;
    rc = ext2_detach_entry(&image, slot, ino);
    ext2_edit_t edit = {.fs = fs};
    ext2_inode_t parent = p->inode;
    parent.i_mtime = parent.i_ctime = rtc_get_current_epoch();
    if (!rc && directory) {
        parent.i_links_count--;
        rc = ext2_adjust_dir_count(fs, ino, -1, &edit);
    }
    if (!rc) rc = ext2_edit_inode(fs, p->ino, &parent, &edit);
    if (!rc) rc = ext2_edit_inode(fs, ino, &inode, &edit);
    if (!rc) rc = ext2_write_dir_block(&edit, &image);
    kfree(image.data);
    if (rc) return ext2_abort_edit(&edit, rc);
    ext2_finish_edit(&edit);
    vfs_mutated();
    ext2_commit_unlink(fs, ino);
    return 0;
}

static int ext2_dir_remove(vfs_node_t *parent, const char *name, bool directory) {
    ext2_node_info_t *p = parent ? parent->device_data : NULL;
    if (!p || parent->flags != VFS_TYPE_DIRECTORY) return ENOTDIR_ERR;
    EXT2_GUARD(p->fs);
    if (p->fs->readonly) return EROFS_ERR;
    uint32_t ino;
    ext2_slot_t slot;
    int rc = ext2_find_entry(p->fs, &p->inode, name, &ino, NULL, &slot);
    if (rc) return rc;
    ext2_inode_t inode;
    if ((rc = ext2_read_inode(p->fs, ino, &inode))) return rc;
    if (((inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR) != directory)
        return directory ? ENOTDIR_ERR : EISDIR_ERR;
    return ext2_unlink_locked(p, slot, ino, inode, directory);
}

static int ext2_dir_unlink(vfs_node_t *parent, const char *name) {
    return ext2_dir_remove(parent, name, false);
}

static int ext2_dir_rmdir(vfs_node_t *parent, const char *name) {
    return ext2_dir_remove(parent, name, true);
}

static int ext2_dir_link(vfs_node_t *parent, vfs_node_t *source, const char *name) {
    ext2_node_info_t *p = parent ? parent->device_data : NULL;
    ext2_node_info_t *s = source ? source->device_data : NULL;
    if (!p || !s || parent->flags != VFS_TYPE_DIRECTORY) return EINVAL_ERR;
    EXT2_GUARD(p->fs);
    if (p->fs != s->fs) return -18;
    if (!s->inode.i_links_count) return ENOENT_ERR;
    if (s->inode.i_links_count == UINT16_MAX) return -31;
    int rc = ext2_can_add(p, name);
    if (rc) return rc;
    uint8_t type = source->flags == VFS_TYPE_SYMLINK ? EXT2_FT_SYMLINK : EXT2_FT_REG_FILE;
    ext2_edit_t edit = {.fs = p->fs};
    ext2_inode_t parent_inode = p->inode, source_inode = s->inode;
    source_inode.i_links_count++;
    rc = ext2_edit_inode(p->fs, s->ino, &source_inode, &edit);
    if (!rc) rc = ext2_add_dir_entry(p->fs, &parent_inode, s->ino, type, name, &edit);
    if (!rc) rc = ext2_edit_inode(p->fs, p->ino, &parent_inode, &edit);
    if (rc) return ext2_abort_edit(&edit, rc);
    ext2_finish_edit(&edit);
    vfs_mutated();
    return 0;
}

static int ext2_symlink_version(vfs_node_t *parent, const char *name, const char *target, file_version_t *out) {
    ext2_node_info_t *p = parent->device_data;
    EXT2_GUARD(p->fs);
    return ext2_create_entry(p, name, EXT2_S_IFLNK | 0777, target, out, NULL);
}

static int ext2_dir_mkdir(vfs_node_t *parent, const char *name, mode_t mode) {
    return ext2_mkdir_version(parent, name, mode, NULL);
}

static int ext2_dir_symlink(vfs_node_t *parent, const char *name, const char *target) {
    return ext2_symlink_version(parent, name, target, NULL);
}

static int ext2_stage(vfs_node_t *parent, const char *name, const char *target, file_version_t *out) {
    return target ? ext2_symlink_version(parent, name, target, out) : ext2_mkdir_version(parent, name, 0700, out);
}

static int ext2_prepare_replace(ext2_fs_t *fs, ext2_slot_t slot, uint32_t expected,
                                uint32_t ino, uint8_t type, ext2_dir_image_t *image) {
    int rc = ext2_load_dir_block(fs, slot, image);
    if (rc) return rc;
    ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(image->data + slot.offset);
    if (entry->inode != expected || entry->rec_len != slot.length) return EIO_ERR;
    entry->inode = ino;
    entry->file_type = type;
    return 0;
}

static int ext2_check_move(ext2_fs_t *fs, uint32_t ino, uint32_t dest) {
    for (uint32_t n = 0; n < fs->sb.s_inodes_count; ++n) {
        if (dest == ino) return EINVAL_ERR;
        if (dest == EXT2_ROOT_INO) return 0;
        ext2_inode_t parent;
        int rc = ext2_read_inode(fs, dest, &parent);
        if (!rc) rc = ext2_find_entry(fs, &parent, "..", &dest, NULL, NULL);
        if (rc) return rc;
    }
    return EIO_ERR;
}

/* bflush includes the hardware barrier. After an error require a successful
 * retry before issuing versions or accepting conditional publication. */
static int ext2_flush(ext2_fs_t *fs) {
    int rc = bflush(fs->dev);
    fs->flush_failed = rc != 0;
    return rc;
}

/* The final private installation rename shortens a staged name in place.
 * Drain all allocation updates and mark the volume clean BEFORE publishing
 * the name. No allocation or second directory entry is needed, and the
 * view is frozen so a reset after publication needs only read-only checks. */
static int ext2_publish(ext2_node_info_t *parent, ext2_slot_t slot, const char *to) {
    ext2_fs_t *fs = parent->fs;
    int rc;
    if ((rc = ext2_reap(fs)) || fs->orphans) return rc ? rc : -16;
    if ((rc = ext2_flush(fs))) return rc;
    ext2_inode_t dir = parent->inode;
    dir.i_mtime = dir.i_ctime = rtc_get_current_epoch();
    if ((rc = ext2_change_inode(parent, dir))) return rc;
    fs->sb.s_state = EXT2_VALID_FS;
    memset(fs->sb.s_last_mounted, 0, sizeof(fs->sb.s_last_mounted));
    fs->readonly = true;
    if ((rc = ext2_sync_super(fs)) || (rc = block_flush(fs->dev))) goto fault;
    buffer_t *buf = bread(fs->dev, slot.block, fs->block_size);
    if (!buf) { rc = EIO_ERR; goto fault; }
    ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(buf->data + slot.offset);
    entry->name_len = strlen(to);
    buf->dirty = true;
    rc = bwrite(buf);
    brelse(buf);
    if (!rc) rc = block_flush(fs->dev);
    if (rc) goto fault;
    return 0;

fault:
    ext2_metadata_fault(fs, rc);
    return ENOTRECOVERABLE_ERR;
}

static int ext2_dir_publish(vfs_node_t *old_parent, const char *old_name,
                            vfs_node_t *new_parent, const char *new_name, unsigned flags,
                            const publish_guard_t *guard) {
    ext2_node_info_t *oldp = old_parent ? old_parent->device_data : NULL;
    ext2_node_info_t *newp = new_parent ? new_parent->device_data : NULL;
    if (!oldp || !newp || oldp->fs != newp->fs) return EINVAL_ERR;
    ext2_fs_t *fs = oldp->fs;
    EXT2_GUARD(fs);
    if (fs->readonly) return EROFS_ERR;
    if (!oldp->inode.i_links_count || !newp->inode.i_links_count) return ENOENT_ERR;
    uint32_t ino = 0; uint8_t type = 0;
    ext2_slot_t from, to = {0}, up = {0};
    int rc = ext2_find_entry(fs, &oldp->inode, old_name, &ino, &type, &from);
    if (guard && rc == ENOENT_ERR) return -11;
    if (rc) return rc;
    if (guard && (rc = ext2_matches(fs, ino, &guard->source))) return rc;
    ext2_inode_t source, target_inode;
    if ((rc = ext2_read_inode(fs, ino, &source))) return rc;
    if (!source.i_links_count) return EIO_ERR;
    if (guard) {
        if (guard->parent.filesystem && (rc = ext2_matches(fs, newp->ino, &guard->parent))) return rc;
        if (guard->epoch && guard->epoch != vfs_epoch()) return -11;
    }
    if (guard && !guard->tree) {
        unsigned kind = source.i_mode & EXT2_S_IFMT;
        if (guard->link_entry) {
            if (kind != EXT2_S_IFREG && kind != EXT2_S_IFLNK) return -11;
        } else if (kind != EXT2_S_IFREG || source.i_links_count != 1) return -11;
    }
    bool directory = (source.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    if (guard && !new_name) return ext2_unlink_locked(oldp, from, ino, source, directory);
    size_t len = new_name ? strlen(new_name) : 0;
    if (!len || len > EXT2_NAME_LEN) return EINVAL_ERR;
    bool moving = directory && newp != oldp;
    if (moving && (rc = ext2_check_move(fs, ino, newp->ino))) return rc;
    uint32_t target = 0;
    rc = ext2_find_entry(fs, &newp->inode, new_name, &target, NULL, &to);
    if (guard) {
        if (rc == ENOENT_ERR && !(flags & RENAME_NOREPLACE)) return -11;
        if (!rc && !(flags & RENAME_NOREPLACE)) {
            if (target == ino) return -11;
            if ((rc = ext2_matches(fs, target, &guard->destination))) return rc;
        }
    }
    if (!rc && (flags & RENAME_NOREPLACE)) return EEXIST_ERR;
    if (rc && rc != ENOENT_ERR) return rc;
    if (!rc && target == ino) return 0;
    if (!rc) {
        if ((rc = ext2_read_inode(fs, target, &target_inode))) return rc;
        if (guard && guard->link_entry && (target_inode.i_mode & EXT2_S_IFMT) != EXT2_S_IFREG &&
            (target_inode.i_mode & EXT2_S_IFMT) != EXT2_S_IFLNK) return -11;
        bool target_dir = (target_inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
        if (directory != target_dir) return directory ? ENOTDIR_ERR : EISDIR_ERR;
        rc = ext2_prepare_unlink(newp, target, &target_inode, directory);
        if (rc) return rc;
    } else {
        uint8_t operation[16];
        if (newp == oldp && type == EXT2_FT_REG_FILE && len < strlen(old_name) &&
            !strncmp(old_name, new_name, len) &&
            block_fresh_mount(fs->dev, operation) == SZPONT_BLK_FRESH_COMMIT)
            return ext2_publish(oldp, from, new_name);
    }

    ext2_inode_t old_dir = oldp->inode, new_dir = newp->inode;
    ext2_inode_t *dest_dir = newp == oldp ? &old_dir : &new_dir;
    uint32_t now = rtc_get_current_epoch();
    old_dir.i_mtime = old_dir.i_ctime = now;
    dest_dir->i_mtime = dest_dir->i_ctime = now;
    if (target && directory) dest_dir->i_links_count--;
    if (moving) {
        uint32_t dotdot;
        rc = ext2_find_entry(fs, &source, "..", &dotdot, NULL, &up);
        if (rc) return rc == ENOENT_ERR ? EIO_ERR : rc;
        if (dotdot != oldp->ino || old_dir.i_links_count <= 2 || source.i_links_count < 2) return EIO_ERR;
        if (dest_dir->i_links_count == UINT16_MAX) return -31;
        old_dir.i_links_count--;
        dest_dir->i_links_count++;
        source.i_mtime = source.i_ctime = now;
    }

    /* Prepare all record changes before publishing any of them. Growth may
     * reserve blocks and indirect pointers, covered by the same undo chain. */
    ext2_edit_t edit = {.fs = fs};
    ext2_dir_image_t src = {0}, dst = {0}, dotdot = {0};
    rc = ext2_load_dir_block(fs, from, &src);
    if (rc) goto done;
    if (moving) {
        rc = ext2_prepare_replace(fs, up, oldp->ino, newp->ino, EXT2_FT_DIR, &dotdot);
        if (rc) goto done;
    }
    if (!target && oldp == newp && ext2_dir_need(len) <= from.length) {
        ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(src.data + from.offset);
        entry->name_len = len;
        memcpy(entry->name, new_name, len);
    } else {
        if (target) rc = ext2_prepare_replace(fs, to, target, ino, type, &dst);
        else rc = ext2_prepare_add(fs, dest_dir, ino, type, new_name, &edit, &dst);
        if (rc) goto done;
        if (dst.block == src.block) {
            if (oldp != newp || dest_dir->i_size != newp->inode.i_size) { rc = EIO_ERR; goto done; }
            kfree(src.data);
            src = dst;
            dst = (ext2_dir_image_t){0};
        }
        rc = ext2_detach_entry(&src, from, ino);
        if (rc) goto done;
    }

    /* Initialize an appended directory block before exposing its new size.
     * Write existing names last, restoring the source first on failure. */
    bool grew = dest_dir->i_size != newp->inode.i_size;
    if (grew) rc = ext2_write_dir_block(&edit, &dst);
    if (!rc) rc = ext2_edit_inode(fs, newp->ino, dest_dir, &edit);
    if (!rc && newp != oldp) rc = ext2_edit_inode(fs, oldp->ino, &old_dir, &edit);
    if (!rc && moving) rc = ext2_edit_inode(fs, ino, &source, &edit);
    if (!rc && moving) rc = ext2_write_dir_block(&edit, &dotdot);
    if (!rc && target) rc = ext2_edit_inode(fs, target, &target_inode, &edit);
    if (!rc && target && directory) rc = ext2_adjust_dir_count(fs, target, -1, &edit);
    if (!rc && dst.data && !grew) rc = ext2_write_dir_block(&edit, &dst);
    if (!rc) rc = ext2_write_dir_block(&edit, &src);
done:
    kfree(dotdot.data);
    kfree(dst.data);
    kfree(src.data);
    if (rc) return ext2_abort_edit(&edit, rc);
    /* Published: only infallible bookkeeping remains. Last-close storage
     * reclamation belongs to ext2_reap, never to the rename result. */
    ext2_finish_edit(&edit);

    vfs_mutated();
    if (target) ext2_commit_unlink(fs, target);
    return 0;
}

static int ext2_dir_rename(vfs_node_t *old_parent, const char *old_name,
                           vfs_node_t *new_parent, const char *new_name, unsigned flags) {
    return ext2_dir_publish(old_parent, old_name, new_parent, new_name, flags, NULL);
}

static void ext2_get_metadata(vfs_node_t *node, vfs_metadata_t *out) {
    ext2_node_info_t *info = node->device_data;
    EXT2_GUARD(info->fs);
    out->size = info->inode.i_size;
    out->blksize = info->fs->block_size;
    out->blocks = info->inode.i_blocks;
    out->times = (vfs_times_t){{info->inode.i_atime, 0}, {info->inode.i_mtime, 0}, {info->inode.i_ctime, 0}};
}

static int ext2_set_times(vfs_node_t *node, const struct timespec_kernel *atime,
                          const struct timespec_kernel *mtime) {
    ext2_node_info_t *info = node->device_data;
    /* Classic ext2 timestamps have whole-second precision. */
    if ((atime && (uint64_t)atime->tv_sec > UINT32_MAX) ||
        (mtime && (uint64_t)mtime->tv_sec > UINT32_MAX)) return -75;
    EXT2_GUARD(info->fs);
    if (info->fs->readonly) return EROFS_ERR;
    ext2_inode_t inode = info->inode;
    if (atime) inode.i_atime = atime->tv_sec;
    if (mtime) inode.i_mtime = mtime->tv_sec;
    inode.i_ctime = rtc_get_current_epoch();
    return ext2_change_inode(info, inode);
}

static int ext2_chmod(vfs_node_t *node, mode_t mode) {
    ext2_node_info_t *info = node ? node->device_data : NULL;
    if (!info || info->fs->readonly) return EROFS_ERR;
    EXT2_GUARD(info->fs);
    if (info->fs->readonly) return EROFS_ERR;
    ext2_inode_t inode = info->inode;
    if ((inode.i_mode & 07777) == (mode & 07777)) return 0;
    inode.i_mode = (inode.i_mode & ~07777) | (mode & 07777);
    inode.i_ctime = rtc_get_current_epoch();
    return ext2_change_inode(info, inode);
}

static int ext2_chown(vfs_node_t *node, uid_t uid, gid_t gid) {
    ext2_node_info_t *info = node ? node->device_data : NULL;
    if (!info || info->fs->readonly) return EROFS_ERR;
    EXT2_GUARD(info->fs);
    if (info->fs->readonly) return EROFS_ERR;
    ext2_inode_t inode = info->inode;
    if (uid != (uid_t)-1) inode.i_uid = (uint16_t)uid;
    if (gid != (gid_t)-1) inode.i_gid = (uint16_t)gid;
    if (inode.i_uid == info->inode.i_uid && inode.i_gid == info->inode.i_gid) return 0;
    inode.i_ctime = rtc_get_current_epoch();
    return ext2_change_inode(info, inode);
}

static ssize_t ext2_readlink(vfs_node_t *node, char *buf, size_t size) {
    ext2_node_info_t *info = node ? node->device_data : NULL;
    if (!info || !buf || !size) return EINVAL_ERR;
    EXT2_GUARD(info->fs);
    size_t len = info->inode.i_size;
    if (len > size) len = size;
    if (!info->inode.i_blocks && info->inode.i_size <= sizeof(info->inode.i_block)) memcpy(buf, info->inode.i_block, len);
    else return ext2_read_locked(info, 0, len, buf);
    return (ssize_t)len;
}

static int ext2_fsync(vfs_node_t *node) {
    ext2_node_info_t *info = node ? node->device_data : NULL;
    if (!info) return EINVAL_ERR;
    EXT2_GUARD(info->fs);
    int rc = ext2_reap(info->fs);
    return rc ? rc : ext2_flush(info->fs);
}

static int ext2_statfs(vfs_node_t *node, struct statfs *stats) {
    ext2_node_info_t *info = node ? node->device_data : NULL;
    if (!info || !stats) return EINVAL_ERR;
    EXT2_GUARD(info->fs);
    ext2_superblock_t *sb = &info->fs->sb;
    /* Read-only mounts need not have passed the writable bitmap checks. */
    if (sb->s_free_blocks_count > sb->s_blocks_count || sb->s_r_blocks_count > sb->s_blocks_count ||
        sb->s_free_inodes_count > sb->s_inodes_count) return EIO_ERR;
    memset(stats, 0, sizeof(*stats));
    stats->f_type = EXT2_MAGIC;
    stats->f_bsize = stats->f_frsize = info->fs->block_size;
    stats->f_blocks = sb->s_blocks_count;
    stats->f_bfree = sb->s_free_blocks_count;
    stats->f_bavail = sb->s_free_blocks_count > sb->s_r_blocks_count
        ? sb->s_free_blocks_count - sb->s_r_blocks_count : 0;
    stats->f_files = sb->s_inodes_count;
    stats->f_ffree = sb->s_free_inodes_count;
    stats->f_namelen = EXT2_NAME_LEN;
    stats->f_flags = info->fs->readonly ? VFS_MOUNT_RO : 0;
    memcpy(stats->f_fsid, sb->s_uuid, sizeof(stats->f_fsid));
    return 0;
}

static int ext2_close(vfs_node_t *node) {
    ext2_node_info_t *info = node->device_data;
    __atomic_sub_fetch(&info->refs, 1, __ATOMIC_RELEASE);
    return 0;
}

static int ext2_retain(vfs_node_t *node) {
    ext2_node_info_t *info = node->device_data;
    __atomic_add_fetch(&info->refs, 1, __ATOMIC_RELAXED);
    return 0;
}

static void ext2_destroy(ext2_fs_t *fs) {
    for (size_t i = 0; i < EXT2_INODE_BUCKETS; i++) {
        ext2_node_info_t *p = fs->nodes[i];
        while (p) {
            ext2_node_info_t *next = p->next;
            kfree(p);
            p = next;
        }
    }
    kfree(fs->group_descs);
    kfree(fs);
}

static int ext2_unmount(vfs_node_t *root) {
    ext2_node_info_t *info = root ? root->device_data : NULL;
    if (!info) return EINVAL_ERR;
    ext2_fs_t *fs = info->fs;
    block_device_t *dev = fs->dev;
    int rc = ext2_reap(fs);
    if (rc || fs->orphans) return rc ? rc : -16;
    rc = ext2_flush(fs);
    if (rc) return rc;
    if (!fs->readonly) {
        fs->sb.s_state = EXT2_VALID_FS;
        if (!memcmp(fs->sb.s_last_mounted, SZPONT_FRESH_MAGIC, 8) ||
            !memcmp(fs->sb.s_last_mounted, SZPONT_RUNTIME_MAGIC, 8))
            memset(fs->sb.s_last_mounted, 0, sizeof(fs->sb.s_last_mounted));
        rc = ext2_sync_super(fs);
        if (!rc) rc = block_flush(dev);
        if (rc) {
            fs->sb.s_state = 0;
            ext2_sync_super(fs);
            return rc;
        }
    }
    ext2_destroy(fs);
    block_release_mount(dev);
    return 0;
}

static int ext2_remount_readonly(vfs_node_t *root) {
    ext2_node_info_t *info = root ? root->device_data : NULL;
    if (!info) return EINVAL_ERR;
    ext2_fs_t *fs = info->fs;
    EXT2_GUARD(fs);
    if (fs->readonly) return 0;
    int rc = ext2_reap(fs);
    if (rc || fs->orphans) return rc ? rc : -16;
    rc = ext2_flush(fs);
    if (rc) return rc;
    fs->sb.s_state = EXT2_VALID_FS;
    rc = ext2_sync_super(fs);
    if (!rc) rc = block_flush(fs->dev);
    if (rc) {
        fs->sb.s_state = 0;
        ext2_sync_super(fs);
        return rc;
    }
    fs->readonly = true;
    return 0;
}

static vfs_ops_t g_ext2_file_ops = {
    .seek_range = ext2_seek_range,
    .get_metadata = ext2_get_metadata, .set_times = ext2_set_times,
    .version = ext2_version,
    .read = ext2_read, .write = ext2_write, .append = ext2_append, .truncate = ext2_truncate,
    .chmod = ext2_chmod, .chown = ext2_chown, .close = ext2_close, .retain = ext2_retain,
    .fsync = ext2_fsync, .statfs = ext2_statfs,
};
static vfs_ops_t g_ext2_dir_ops = {
    .get_metadata = ext2_get_metadata, .set_times = ext2_set_times,
    .version = ext2_version, .stage = ext2_stage, .readdir_checked = ext2_readdir_checked,
    .readdir = ext2_readdir, .finddir = ext2_finddir, .finddir_checked = ext2_finddir_checked, .create = ext2_dir_create,
    .mkdir = ext2_dir_mkdir, .unlink = ext2_dir_unlink, .rmdir = ext2_dir_rmdir,
    .create_pinned = ext2_create_pinned, .publish = ext2_dir_publish,
    .rename = ext2_dir_rename, .link = ext2_dir_link, .symlink = ext2_dir_symlink,
    .chmod = ext2_chmod, .chown = ext2_chown, .close = ext2_close, .retain = ext2_retain,
    .fsync = ext2_fsync, .statfs = ext2_statfs, .unmount = ext2_unmount,
    .remount_readonly = ext2_remount_readonly,
};
static vfs_ops_t g_ext2_symlink_ops = {
    .get_metadata = ext2_get_metadata, .set_times = ext2_set_times,
    .version = ext2_version,
    .readlink = ext2_readlink, .close = ext2_close, .retain = ext2_retain, .fsync = ext2_fsync,
};

static bool ext2_has_super(uint32_t group, bool sparse) {
    if (!sparse || group <= 1) return true;
    for (uint32_t base = 3; base <= 7; base += 2) {
        uint32_t n = group;
        while (n % base == 0) n /= base;
        if (n == 1) return true;
    }
    return false;
}

static bool ext2_valid_groups(ext2_fs_t *fs, bool check_bitmaps) {
    size_t table_len = DIV_ROUND_UP(fs->sb.s_inodes_per_group * fs->inode_size, fs->block_size);
    uint32_t reserved = 1 + DIV_ROUND_UP(fs->group_count * sizeof(ext2_group_desc_t), fs->block_size);
    uint64_t free_blocks = 0, free_inodes = 0;
    for (uint32_t i = 0; i < fs->group_count; ++i) {
        uint32_t first = ext2_group_first(fs, i), end = first + ext2_group_blocks(fs, i);
        uint64_t data = (uint64_t)first + (ext2_has_super(i, fs->sb.s_feature_ro_compat & 1) ? reserved : 0);
        ext2_group_desc_t *gd = &fs->group_descs[i];
        uint32_t blocks = gd->bg_block_bitmap, inodes = gd->bg_inode_bitmap, table = gd->bg_inode_table;
        if (blocks < data || blocks >= end || inodes < data || inodes >= end || blocks == inodes ||
            table < data || table + table_len > end ||
            (blocks >= table && blocks < table + table_len) ||
            (inodes >= table && inodes < table + table_len)) return false;
        if (!check_bitmaps) continue;
        buffer_t *buf = bread(fs->dev, blocks, fs->block_size);
        if (!buf) return false;
        uint32_t count = 0;
        for (uint32_t b = first; b < end; ++b) {
            uint32_t bit = b - first;
            if (buf->data[bit / 8] & (1U << (bit % 8))) continue;
            if (b < data || b == blocks || b == inodes || (b >= table && b < table + table_len)) {
                brelse(buf);
                return false;
            }
            count++;
        }
        brelse(buf);
        if (count != gd->bg_free_blocks_count) return false;
        free_blocks += count;
        buf = bread(fs->dev, inodes, fs->block_size);
        if (!buf) return false;
        count = 0;
        for (uint32_t bit = 0; bit < fs->sb.s_inodes_per_group; ++bit) {
            if (buf->data[bit / 8] & (1U << (bit % 8))) continue;
            if (!i && bit + 1 < fs->sb.s_first_ino) { brelse(buf); return false; }
            count++;
        }
        brelse(buf);
        if (count != gd->bg_free_inodes_count) return false;
        free_inodes += count;
    }
    return !check_bitmaps || (free_blocks == fs->sb.s_free_blocks_count && free_inodes == fs->sb.s_free_inodes_count);
}

static int ext2_begin_write(ext2_fs_t *fs) {
    fs->sb.s_state = 0;
    fs->sb.s_mnt_count++;
    int rc = ext2_sync_super(fs);
    return rc ? rc : block_flush(fs->dev);
}

int ext2_promote_boot(vfs_node_t *root) {
    ext2_node_info_t *info = root->device_data;
    ext2_fs_t *fs = info->fs;
    EXT2_GUARD(fs);
    if (!fs->readonly || !block_promote_mount(fs->dev)) return EROFS_ERR;
    /* Even a failed flush now needs writable unmount cleanup. VFS keeps
     * the mount read-only to callers until the superblock is durable. */
    fs->readonly = false;
    return ext2_begin_write(fs);
}

int ext2_mount(block_device_t *dev, bool readonly, bool staged, vfs_node_t **out_root) {
    if (out_root) *out_root = NULL;
    if (!dev || !out_root) return EINVAL_ERR;
    uint8_t raw[1024];
    if (block_read_bytes(dev, 1024, sizeof(raw), raw) != (ssize_t)sizeof(raw)) return EIO_ERR;
    ext2_superblock_t *sb = (ext2_superblock_t *)raw;
    if (sb->s_magic != EXT2_MAGIC) return -19;
    if (sb->s_log_block_size > 2 || !sb->s_blocks_per_group || !sb->s_inodes_per_group ||
        sb->s_blocks_count <= sb->s_first_data_block || sb->s_inodes_count < EXT2_ROOT_INO ||
        sb->s_first_data_block != (sb->s_log_block_size == 0) ||
        (sb->s_feature_incompat & ~2U)) return EINVAL_ERR;
    /* Only an interrupted private mount from this exact operation can be
     * replayed. Even read-only recovery probes must pass writable geometry,
     * allocation bitmap and free-counter checks before granting replay. */
    char tag[sizeof(sb->s_last_mounted)] = SZPONT_FRESH_MAGIC;
    unsigned long phase = block_fresh_mount(dev, (uint8_t *)tag + 8);
    if (phase == SZPONT_BLK_RESERVE_RUNTIME || phase == SZPONT_BLK_RESERVE_RUNTIME_ESP)
        memcpy(tag, SZPONT_RUNTIME_MAGIC, 8);
    bool strict = !readonly || phase || staged;
    bool replay = phase && phase != SZPONT_BLK_FRESH_FINAL && !sb->s_state &&
                  !memcmp(sb->s_last_mounted, tag, sizeof(tag));
    if (strict && ((sb->s_state != EXT2_VALID_FS && !replay) || sb->s_last_orphan || sb->s_feature_compat ||
                      sb->s_feature_incompat != 2 || (sb->s_feature_ro_compat & ~3U) ||
                      sb->s_rev_level != 1 || sb->s_first_ino < 11 || sb->s_first_ino > sb->s_inodes_per_group)) {
        klog_warn("ext2: %s is unclean or uses unsupported features, refusing writable mount", dev->name);
        return EROFS_ERR;
    }
    ext2_fs_t *fs = kzalloc(sizeof(*fs));
    if (!fs) return -12;
    fs->dev = dev;
    fs->sb = *sb;
    fs->volume_id = ext2_volume_id(sb);
    fs->block_size = 1024UL << sb->s_log_block_size;
    fs->inode_size = sb->s_rev_level ? sb->s_inode_size : 128;
    fs->group_count = DIV_ROUND_UP((size_t)sb->s_blocks_count - sb->s_first_data_block,
                                   sb->s_blocks_per_group);
    fs->readonly = readonly;
    wait_queue_init(&fs->available);
    if (fs->block_size < dev->sector_size || fs->block_size > BCACHE_MAX_BLOCK_SIZE ||
        fs->inode_size < sizeof(ext2_inode_t) || fs->block_size % fs->inode_size ||
        sb->s_blocks_per_group > fs->block_size * 8 || sb->s_inodes_per_group > fs->block_size * 8 ||
        fs->group_count * sb->s_inodes_per_group != sb->s_inodes_count ||
        !fs->group_count || !dev->sector_size || fs->block_size % dev->sector_size ||
        sb->s_blocks_count > dev->sector_count / (fs->block_size / dev->sector_size)) {
        kfree(fs); return EINVAL_ERR;
    }
    size_t table_size = fs->group_count * sizeof(ext2_group_desc_t);
    /* The entire primary descriptor table must fit in group zero, ahead
     * of both bitmaps and the inode table. Bound allocation from geometry. */
    size_t desc_blocks = DIV_ROUND_UP(table_size, fs->block_size);
    size_t inode_blocks = DIV_ROUND_UP((size_t)sb->s_inodes_per_group * fs->inode_size, fs->block_size);
    if (3 + desc_blocks + inode_blocks > ext2_group_blocks(fs, 0)) {
        kfree(fs); return EINVAL_ERR;
    }
    fs->group_descs = kmalloc(table_size);
    if (!fs->group_descs) { kfree(fs); return -12; }
    uint32_t first_desc = fs->block_size == 1024 ? 2 : 1;
    for (size_t i = 0; i < desc_blocks; ++i) {
        buffer_t *buf = bread(dev, first_desc + i, fs->block_size);
        if (!buf) { kfree(fs->group_descs); kfree(fs); return EIO_ERR; }
        size_t n = MIN(fs->block_size, table_size - i * fs->block_size);
        memcpy((uint8_t *)fs->group_descs + i * fs->block_size, buf->data, n);
        brelse(buf);
    }
    if (!ext2_valid_groups(fs, strict)) { kfree(fs->group_descs); kfree(fs); return EINVAL_ERR; }
    vfs_node_t *root = ext2_get_node(fs, EXT2_ROOT_INO);
    if (!root || root->flags != VFS_TYPE_DIRECTORY) { ext2_destroy(fs); return EIO_ERR; }
    if (!readonly) {
        if (phase) memcpy(fs->sb.s_last_mounted, tag, sizeof(tag));
        int rc = ext2_begin_write(fs);
        if (rc) { ext2_destroy(fs); return rc; }
    }
    *out_root = root;
    klog_info("ext2: %s, %u blocks of %lu bytes, %lu groups", dev->name,
              sb->s_blocks_count, fs->block_size, fs->group_count);
    return 0;
}
