#ifndef SZPONTOS_FS_VFS_H
#define SZPONTOS_FS_VFS_H

#include <kernel/types.h>
#include <drivers/rtc.h>

typedef struct vfs_times {
    struct timespec_kernel atime, mtime, ctime;
} vfs_times_t;

#define VFS_TYPE_FILE 1
#define VFS_TYPE_DIRECTORY 2
#define VFS_TYPE_CHARDEVICE 3
#define VFS_TYPE_BLOCKDEVICE 4
#define VFS_TYPE_PIPE 5
#define VFS_TYPE_SYMLINK 6
#define VFS_TYPE_SOCKET 7

#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_RDWR 0x0002
#define O_CREAT 0x0040
#define O_EXCL 0x0080
#define O_NOCTTY 0x0100
#define O_TRUNC 0x0200
#define O_APPEND 0x0400

#define RENAME_NOREPLACE 0x00000001U

typedef struct file_version {
    uint64_t filesystem, inode, generation, changes;
} file_version_t;

typedef struct publish_guard {
    file_version_t source, destination, parent;
    uint64_t epoch;
    bool tree;
    bool link_entry; /* sibling guard for symlinks and multiply linked files */
} publish_guard_t;

uint64_t vfs_unique_id(void);
uint64_t vfs_epoch(void);
void vfs_mutated(void);
int vfs_stage(const char *path, const char *target, file_version_t *out);
bool vfs_version_matches(const file_version_t *actual, const file_version_t *expected);
int vfs_publish(const char *oldpath, const char *newpath, unsigned flags, const publish_guard_t *guard);

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

struct vfs_node;
struct file_descriptor;
struct vfs_mount;
struct process;
struct thread;

struct statfs {
    uint64_t f_type, f_bsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    uint32_t f_fsid[2];
    uint64_t f_namelen, f_frsize, f_flags, f_spare[4];
};

#define VFS_MOUNT_RO 1U
#define VFS_MOUNT_REMOUNT 32U
#define VFS_MOUNT_MOVE 8192U

typedef struct vfs_dirent {
    char name[128];
    uint32_t inode;
    uint32_t type;
} vfs_dirent_t;

#define VFS_READ 4
#define VFS_WRITE 2
#define VFS_EXEC 1

#ifndef S_IFMT
#define S_IFMT   0170000
#define S_IFIFO  0010000
#define S_IFCHR  0020000
#define S_IFDIR  0040000
#define S_IFBLK  0060000
#define S_IFREG  0100000
#define S_IFLNK  0120000
#define S_IFSOCK 0140000

#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#endif

typedef struct vfs_metadata {
    vfs_times_t times;
    uint64_t size, blksize, blocks; /* Logical bytes, preferred I/O bytes, allocated 512-byte sectors. */
} vfs_metadata_t;

typedef struct vfs_ops {
    ssize_t (*read)(struct vfs_node *node, off_t offset, size_t size, void *buffer);
    ssize_t (*write)(struct vfs_node *node, off_t offset, size_t size, const void *buffer);
    int (*open)(struct vfs_node *node, uint32_t flags);
    int (*close)(struct vfs_node *node);
    struct vfs_dirent *(*readdir)(struct vfs_node *node, uint32_t index);
    struct vfs_node *(*finddir)(struct vfs_node *node, const char *name);
    int (*create)(struct vfs_node *parent, const char *name, mode_t mode);
    int (*mkdir)(struct vfs_node *parent, const char *name, mode_t mode);
    int (*chmod)(struct vfs_node *node, mode_t mode);
    int (*chown)(struct vfs_node *node, uid_t uid, gid_t gid);
    int (*unlink)(struct vfs_node *parent, const char *name);
    int (*ioctl)(struct vfs_node *node, uint64_t request, uintptr_t arg);
    int (*rename)(struct vfs_node *old_parent, const char *old_name, struct vfs_node *new_parent, const char *new_name, unsigned flags);
    int (*rmdir)(struct vfs_node *parent, const char *name);
    int (*truncate)(struct vfs_node *node, off_t length);
    int (*symlink)(struct vfs_node *parent, const char *name, const char *target);
    ssize_t (*readlink)(struct vfs_node *node, char *buf, size_t bufsiz);
    int (*link)(struct vfs_node *parent, struct vfs_node *source, const char *new_name);
    int (*access)(struct vfs_node *node, int mode);
    int (*mmap)(struct vfs_node *node, void *addr, size_t length, int prot, int flags, off_t offset, void **out_vaddr);
    int (*mknod)(struct vfs_node *parent, const char *name, mode_t mode, dev_t dev);
    int (*fsync)(struct vfs_node *node);
    int (*statfs)(struct vfs_node *root, struct statfs *stats);
    int (*unmount)(struct vfs_node *root);
    int (*retain)(struct vfs_node *node);
    ssize_t (*append)(struct vfs_node *node, size_t size, const void *buffer, off_t *end);
    int (*remount_readonly)(struct vfs_node *root);
    /* Nonblocking readiness for an open file description. Drivers providing
     * this callback publish source-specific vfs_poll_notify masks when an
     * operation may newly make data/space/status available. A drain must not
     * publish another read event merely because bytes remain readable.
     * Waiting callers register before rechecking; this callback never sleeps. */
    short (*poll)(struct file_descriptor *file, short events);
    /* Preserve storage errors for callers that must prove absence. */
    struct vfs_node *(*finddir_checked)(struct vfs_node *node, const char *name, int *error);
    int (*stage)(struct vfs_node *, const char *, const char *, file_version_t *);
    int (*readdir_checked)(struct vfs_node *, uint32_t, struct vfs_dirent **);
    int (*version)(struct vfs_node *, file_version_t *);
    /* Pin the newly created inode before releasing the namespace lock. */
    int (*create_pinned)(struct vfs_node *, const char *, mode_t, struct vfs_node **);
    int (*publish)(struct vfs_node *, const char *, struct vfs_node *, const char *, unsigned,
                   const publish_guard_t *);
    /* Stateful devices share a client across dup/fork, not across opens. */
    ssize_t (*file_read)(struct file_descriptor *, void *, size_t);
    int (*file_ioctl)(struct file_descriptor *, uint64_t, void *);
    void (*file_release)(struct file_descriptor *);
    void (*get_metadata)(struct vfs_node *, vfs_metadata_t *);
    int (*set_times)(struct vfs_node *, const struct timespec_kernel *, const struct timespec_kernel *);
    /* Called after removing an fd, while its description is still pinned. */
    void (*file_detach)(struct file_descriptor *);
    /* First matching byte at or after offset, or negative errno. */
    off_t (*seek_range)(struct vfs_node *, off_t offset, bool data);
} vfs_ops_t;

typedef struct vfs_node {
    char name[128];
    uint32_t flags; /* VFS_TYPE_* */
    uint32_t inode;
    size_t length;
    uint32_t uid;
    uint32_t gid;
    uint32_t permissions;
    uint32_t rdev;        /* Device ID (major/minor) for char/block devices */
    vfs_ops_t *ops;
    void *device_data;    /* Driver private data */
    struct vfs_node *ptr; /* Mount point or symlink redirection */
    /* Advisory lock state (flock) */
    int lock_count;       /* -1 exclusive, otherwise number of shared holders */
    struct vfs_mount *mount;
    uint32_t nlink;
} vfs_node_t;

typedef struct file_descriptor {
    vfs_node_t *node;
    off_t offset;
    uint32_t flags;
    uint32_t refcount;
    char *open_path;
    int flock_mode;
    uint8_t position_lock; /* Shared by dup/fork: free, held, contended. */
    union {
        void *private_data;              /* Device-specific client state. */
        struct inotify_binding *notify;  /* Named regular files and directories. */
    };
} file_descriptor_t;

typedef struct vfs_mount_info {
    char path[128];
    char name[48];
    char type[16];
    uint32_t flags;
} vfs_mount_info_t;

void vfs_init(void);
int vfs_mount(const char *path, vfs_node_t *node);
int vfs_mount_fs(const char *path, vfs_node_t *node, const char *source, const char *type, uint32_t flags);
/* On success the mount consumes the optional reservation reference. */
int vfs_mount_device(const char *source, const char *target, const char *type, uint32_t flags,
                     file_descriptor_t *reservation);
int vfs_unmount(const char *path);
int vfs_move_mount(const char *source, const char *target);
int vfs_pivot_root(const char *new_root, const char *put_old);
int vfs_remount(const char *path, bool readonly);
int vfs_pin_lookup(vfs_node_t *node);
void vfs_release_lookups(struct thread *thread);
void vfs_set_cwd_mount(struct process *proc, struct vfs_mount *mount);
void vfs_release_mount_owner(struct process *proc);
/* RAM and disk filesystems may both provide retain/close lifetime hooks. */
bool vfs_managed_node(vfs_node_t *node);
int vfs_retain_file(vfs_node_t *node);
int vfs_track_mapping(struct process *proc, vfs_node_t *node, uintptr_t start, size_t span);
int vfs_unmap_range(struct process *proc, uintptr_t start, size_t span);
bool vfs_clone_mappings(struct process *parent, struct process *child);
void vfs_release_mappings(struct process *proc);
void vfs_get_metadata(vfs_node_t *node, vfs_metadata_t *out);
int vfs_statfs(vfs_node_t *node, struct statfs *stats);
bool vfs_readonly(vfs_node_t *node);
typedef struct vfs_entry {
    vfs_node_t *parent;
    char name[128];
} vfs_entry_t;
/* The caller holds base until the operation completes. A missing final
 * component is valid only for creation; entry then identifies its parent. */
typedef struct vfs_path {
    vfs_node_t *node;
    vfs_entry_t entry;
    char path[256];
} vfs_path_t;
#define VFS_PATH_CAPACITY sizeof(((vfs_path_t *)0)->path)
#define VFS_NAME_CAPACITY sizeof(((vfs_entry_t *)0)->name)
enum {
    VFS_FOLLOW = 1,
    VFS_CREATE = 2,
    VFS_MKDIR = 4,
    VFS_REMOVE = 8,
    VFS_REAL_IDS = 16,
};
int vfs_walk_at(file_descriptor_t *base, const char *path, unsigned flags, vfs_path_t *out);
int vfs_create_at(vfs_path_t *dest, mode_t mode, dev_t dev, bool directory);
int vfs_remove_at(vfs_path_t *target, bool directory);
int vfs_link_at(vfs_node_t *source, vfs_path_t *dest);
int vfs_access_node(vfs_node_t *node, int mode, bool real_ids);
ssize_t vfs_readlink_node(vfs_node_t *node, char *buf, size_t size);
vfs_node_t *vfs_lookup_entry(const char *path, bool follow, vfs_entry_t *entry);
vfs_node_t *vfs_lookup(const char *path);
vfs_node_t *vfs_lookup_nofollow(const char *path);
vfs_node_t *vfs_lookup_nofollow_checked(const char *path, int *error);
int vfs_unlink(const char *path);
int vfs_mkdir(const char *path, mode_t mode);
int vfs_mknod(const char *path, mode_t mode, dev_t dev);
int vfs_rmdir(const char *path);
int vfs_rename(const char *oldpath, const char *newpath, unsigned flags);
int vfs_truncate(const char *path, off_t length);
int vfs_truncate_node(vfs_node_t *node, off_t length);
int vfs_chmod_node(vfs_node_t *node, mode_t mode);
int vfs_chown_node(vfs_node_t *node, uid_t uid, gid_t gid);
int vfs_symlink(const char *target, const char *linkpath);
int vfs_link(const char *oldpath, const char *newpath);
ssize_t vfs_readlink(const char *path, char *buf, size_t bufsiz);
int vfs_access(const char *path, int mode);
int vfs_check_permission(vfs_node_t *node, int mask);
int vfs_normalize_path(const char *src, char *dst, size_t dst_size);
int vfs_resolve_path(const char *src, char *dst, size_t dst_size);
size_t vfs_get_mount_list(vfs_mount_info_t *buf, size_t max_count);
uint32_t vfs_device_id(const vfs_node_t *node);

/* High level POSIX-like VFS calls */
int vfs_open(const char *path, int flags, mode_t mode);
int vfs_close(int fd);
ssize_t vfs_read(int fd, void *buf, size_t count);
ssize_t vfs_write(int fd, const void *buf, size_t count);
off_t vfs_lseek(int fd, off_t offset, int whence);
int vfs_chmod(const char *path, mode_t mode);
int vfs_chown(const char *path, uid_t uid, gid_t gid);
/* File descriptor lifecycle */
void fd_release(file_descriptor_t *f);
bool fd_try_flock(file_descriptor_t *file, int operation);
/* Pin/detach an FD table entry against concurrent close. Final release calls
 * epoll_file_release before destroying the open file description. */
file_descriptor_t *fd_get(struct process *proc, int fd);
file_descriptor_t *fd_get_by_node(struct process *proc, const vfs_node_t *node);
file_descriptor_t *fd_take(struct process *proc, int fd);
bool fd_install_at(struct process *proc, int fd, file_descriptor_t *file, bool cloexec);
bool fd_try_retain(file_descriptor_t *file);
short vfs_poll_node(file_descriptor_t *fdesc, short events);

/* Standard poll(2) / epoll event mask flags */
#ifndef POLLIN
#define POLLIN      0x0001
#define POLLPRI     0x0002
#define POLLOUT     0x0004
#define POLLERR     0x0008
#define POLLHUP     0x0010
#define POLLNVAL    0x0020
#define POLLRDNORM  0x0040
#define POLLRDBAND  0x0080
#define POLLWRNORM  0x0100
#define POLLWRBAND  0x0200
#endif

#endif /* SZPONTOS_FS_VFS_H */
