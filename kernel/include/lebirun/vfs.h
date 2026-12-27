#ifndef VFS_H
#define VFS_H

#include <stdint.h>
#include <stddef.h>

#define VFS_FILE        0x01
#define VFS_DIRECTORY   0x02
#define VFS_CHARDEVICE  0x03
#define VFS_BLOCKDEVICE 0x04
#define VFS_PIPE        0x05
#define VFS_SYMLINK     0x06
#define VFS_SOCKET      0x07
#define VFS_MOUNTPOINT  0x08
#define VFS_DYNAMIC     0x10
#define VFS_EMBEDDED    0x20
#define VFS_NAME_DYNAMIC 0x40
#define VFS_USER_READ   0x80
#define VFS_MMAP        0x100
#define VFS_UNLINKED    0x200
#define VFS_LINGER_PARENT 0x400
#define VFS_DETACHED_ROOT 0x800
#define VFS_DETACHED_FLAGS_SHIFT 12

#define VFS_TYPE_MASK   0x07
#define VFS_GET_TYPE(flags) ((flags) & VFS_TYPE_MASK)

#define VFS_RENAME_NOREPLACE 1

#define VFS_O_RDONLY    0x0000
#define VFS_O_WRONLY    0x0001
#define VFS_O_RDWR      0x0002
#define VFS_O_CREAT     0x0040
#define VFS_O_EXCL      0x0080
#define VFS_O_NOCTTY    0x0100
#define VFS_O_TRUNC     0x0200
#define VFS_O_APPEND    0x0400
#define VFS_O_NONBLOCK  0x0800
#define VFS_O_DIRECTORY 0x10000
#define VFS_O_NOFOLLOW  0x20000
#define VFS_O_TMPFILE   0x410000
#define VFS_O_CLOEXEC   0x80000
#define VFS_O_PATH      0x200000

#define VFS_CREATE_EXCL   (1ULL << 32)
#define VFS_CREATE_SOCKET (1ULL << 33)

#define VFS_SEEK_SET    0
#define VFS_SEEK_CUR    1
#define VFS_SEEK_END    2
#define VFS_SEEK_DATA   3
#define VFS_SEEK_HOLE   4

#define VFS_PERM_READ   0x04
#define VFS_PERM_WRITE  0x02
#define VFS_PERM_EXEC   0x01

#define VFS_MAX_NAME    64
#define VFS_NODE_INLINE_NAME 16
#define VFS_READDIR_END 1
#define VFS_READDIR_IO -5
#define VFS_READDIR_NOMEM -12

struct vfs_node;
struct dirent;
struct squashfs_transfer_cache;
struct task;

typedef struct dirent {
    union {
        char name[VFS_MAX_NAME];
        char *dynamic_name;
    };
    uint64_t inode;
    uint8_t type;
    uint8_t name_dynamic;
} dirent_t;

typedef uint64_t (*read_type_t)(struct vfs_node *, uint64_t offset, uint64_t size, uint8_t *buffer);
typedef uint64_t (*write_type_t)(struct vfs_node *, uint64_t offset, uint64_t size, uint8_t *buffer);
typedef void (*open_type_t)(struct vfs_node *, uint64_t flags);
typedef void (*close_type_t)(struct vfs_node *);
typedef struct dirent *(*readdir_type_t)(struct vfs_node *, uint64_t index);
typedef int (*readdir_next_type_t)(struct vfs_node *, uint64_t *cookie,
                                   struct dirent *entry);
typedef struct vfs_node *(*finddir_type_t)(struct vfs_node *, const char *name);
typedef int (*create_type_t)(struct vfs_node *parent, const char *name, uint64_t flags);
typedef int (*unlink_type_t)(struct vfs_node *parent, const char *name);
typedef int (*mkdir_type_t)(struct vfs_node *parent, const char *name, uint64_t perms);
typedef int (*symlink_type_t)(struct vfs_node *parent, const char *name, const char *target);
typedef int (*truncate_type_t)(struct vfs_node *, uint64_t length);
typedef int (*rename_type_t)(struct vfs_node *old_parent, const char *old_name, struct vfs_node *new_parent, const char *new_name, unsigned int flags);
typedef int (*chmod_type_t)(struct vfs_node *, uint64_t mode);
typedef int (*chown_type_t)(struct vfs_node *, uint64_t uid, uint64_t gid);
typedef int (*ioctl_type_t)(struct vfs_node *, unsigned long request, void *arg);
typedef struct {
    int64_t sec;
    uint32_t nsec;
} vfs_time_t;

#define VFS_TIME_OMIT UINT32_MAX

typedef int (*set_times_type_t)(struct vfs_node *, const vfs_time_t times[3]);

typedef struct vfs_node_ops {
    create_type_t create;
    unlink_type_t unlink;
    mkdir_type_t mkdir;
    symlink_type_t symlink;
    truncate_type_t truncate;
    rename_type_t rename;
    chmod_type_t chmod;
    chown_type_t chown;
    readdir_next_type_t readdir_next;
    set_times_type_t set_times;
    write_type_t writeback;
    int (*seek_sparse)(struct vfs_node *, uint64_t *offset, int whence);
    void (*stat_usage)(struct vfs_node *, uint64_t *links, uint64_t *blocks);
} vfs_node_ops_t;

typedef struct vfs_node {
    union {
        char name[VFS_NODE_INLINE_NAME];
        char *dynamic_name;
    };
    uint64_t inode;
    uint64_t length;
    uint64_t impl;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
    uint32_t atime_nsec;
    uint32_t mtime_nsec;
    uint32_t ctime_nsec;
    uint32_t mask;
    uint32_t uid;
    uint32_t gid;
    uint32_t flags;
    
    read_type_t read;
    write_type_t write;
    open_type_t open;
    close_type_t close;
    readdir_type_t readdir;
    finddir_type_t finddir;
    ioctl_type_t ioctl;
    const vfs_node_ops_t *ops;
    
    struct vfs_node *ptr;
    struct vfs_node *parent;
    uint64_t ref_count;
    void *private_data;
} vfs_node_t;

const char *vfs_node_name(const vfs_node_t *node);
int vfs_node_set_name(vfs_node_t *node, const char *name);
int vfs_node_set_name_n(vfs_node_t *node, const char *name, size_t length);
void vfs_node_release_name(vfs_node_t *node);
const char *vfs_dirent_name(const dirent_t *entry);
int vfs_dirent_set_name(dirent_t *entry, const char *name);
int vfs_dirent_set_name_n(dirent_t *entry, const char *name, size_t length);
void vfs_dirent_release_name(dirent_t *entry);

typedef struct {
    uint64_t type;
    uint64_t bsize;
    uint64_t blocks;
    uint64_t bfree;
    uint64_t reserved;
    uint64_t files;
    uint64_t ffree;
} vfs_statfs_t;

typedef struct vfs_fs_type {
    const char *name;
    vfs_node_t *(*mount)(const char *device, const char *mountpoint);
    vfs_node_t *(*mount_data)(const char *device, const char *mountpoint,
                              const char *data);
    int (*unmount)(vfs_node_t *mountpoint);
    int (*sync)(vfs_node_t *node, int data_only);
    int (*statfs)(vfs_node_t *root, vfs_statfs_t *st);
    uint64_t (*mount_flags)(vfs_node_t *root);
    struct vfs_fs_type *next;
} vfs_fs_type_t;

typedef struct {
    char *path;
    char *device;
    size_t path_length;
    vfs_node_t *root;
    vfs_node_t *covered;
    vfs_fs_type_t *fs_type;
    int in_use;
    int expiry_marked;
    uint64_t flags;
    uint64_t device_id;
} vfs_mount_t;

typedef struct vfs_mnt_ns vfs_mnt_ns_t;

vfs_mnt_ns_t *vfs_task_ns(void);
int vfs_unshare_ns(struct task *task);
int vfs_mnt_ns_fork(struct task *parent, struct task *child);
void vfs_mnt_ns_release(struct task *task);

#define VFS_MS_RDONLY   1
#define VFS_MS_NOSUID   2
#define VFS_MS_NODEV    4
#define VFS_MS_NOEXEC   8
#define VFS_MS_REMOUNT  32
#define VFS_MNT_FORCE   1
#define VFS_MNT_DETACH  2
#define VFS_MNT_EXPIRE  4
#define VFS_UMOUNT_NOFOLLOW 8

void vfs_init(void);

int vfs_register_fs(vfs_fs_type_t *fs);
uint64_t vfs_readonly_mount_flags(vfs_node_t *root);
int vfs_unregister_fs(const char *name);
vfs_fs_type_t *vfs_find_fs(const char *name);

int vfs_mount(const char *device, const char *mountpoint, const char *fs_type);
int vfs_mount_flags(const char *device, const char *mountpoint, const char *fs_type, uint64_t flags, const char *data);
int vfs_unmount(const char *mountpoint);
int vfs_unmount_path(const char *path, unsigned int flags);
int vfs_remove_mount(const char *mountpoint);

uint64_t vfs_read(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer);
uint64_t vfs_read_phys_page(vfs_node_t *node, uint64_t offset, uint64_t size,
                            uint64_t phys_addr, uint64_t phys_offset);
uint64_t vfs_write(vfs_node_t *node, uint64_t offset, uint64_t size, uint8_t *buffer);
int vfs_truncate(vfs_node_t *node, uint64_t size);
int vfs_seek_sparse(vfs_node_t *node, uint64_t *offset, int whence);
uint64_t vfs_writeback(vfs_node_t *node, uint64_t offset, uint64_t size,
                       uint8_t *buffer);
int vfs_write_mapped(vfs_node_t *node, uint64_t offset, uint64_t size,
                     uint64_t pml4, uint64_t address, uint8_t **buffer);
uint64_t vfs_transfer_window_size(vfs_node_t *node);
int vfs_transfer_reuse_supported(vfs_node_t *node);
uint64_t vfs_transfer_read(vfs_node_t *node, uint64_t offset, uint64_t size,
                           uint8_t *buffer, uint64_t capacity);
uint64_t vfs_transfer_read_view(vfs_node_t *node, uint64_t offset,
                                uint64_t size,
                                struct squashfs_transfer_cache *cache,
                                uint8_t **view);
uint64_t vfs_transfer_write(vfs_node_t *node, uint64_t offset, uint64_t size,
                            uint8_t *buffer, uint8_t *scratch,
                            uint64_t scratch_capacity);
void vfs_pin(vfs_node_t *node);
void vfs_unpin(vfs_node_t *node);
void vfs_open(vfs_node_t *node, uint64_t flags);
void vfs_close(vfs_node_t *node);
void vfs_lookup_hazard_set(vfs_node_t *node);
void vfs_lookup_hazard_clear(vfs_node_t *node);
int vfs_lookup_hazard_contains(vfs_node_t *node);

dirent_t *vfs_readdir(vfs_node_t *node, uint64_t index);
int vfs_readdir_copy(vfs_node_t *node, uint64_t index, dirent_t *entry);
int vfs_readdir_next_copy(vfs_node_t *node, uint64_t *cookie,
                          dirent_t *entry);
vfs_node_t *vfs_finddir(vfs_node_t *node, const char *name);
int vfs_create(vfs_node_t *parent, const char *name, uint64_t flags);
int vfs_unlink(vfs_node_t *parent, const char *name);
int vfs_unlink_checked(vfs_node_t *parent, const char *name, int remove_directory);
int vfs_mkdir(vfs_node_t *parent, const char *name, uint64_t perms);
int vfs_rename(vfs_node_t *old_parent, const char *old_name,
               vfs_node_t *new_parent, const char *new_name, unsigned int flags);

vfs_node_t *vfs_namei(const char *path);
vfs_node_t *vfs_namei_nofollow(const char *path);
vfs_node_t *vfs_resolve_at(vfs_node_t *base, const char *path, int follow_final,
                           int real_ids, int *error);
vfs_node_t *vfs_namei_error(const char *path, int follow_final, int *error);
vfs_node_t *vfs_namei_access(const char *path, int follow_final,
                            int real_ids, int *error);
void vfs_block_squashfs_access(void);
vfs_node_t *vfs_lookup(const char *path);
void vfs_release(vfs_node_t *node);
char *vfs_get_path(vfs_node_t *node, char *buf, size_t size);
char *vfs_get_path_alloc(vfs_node_t *node);
int vfs_split_path_alloc(const char *path, char **parent_out,
                         char **name_out);

int vfs_sync_node(vfs_node_t *node, int data_only);
int vfs_sync_all(int data_only);
int vfs_set_times(vfs_node_t *node, const vfs_time_t times[3]);
int vfs_mknod(vfs_node_t *parent, const char *name, uint64_t mode);
int vfs_exchange(vfs_node_t *old_parent, const char *old_name,
                 vfs_node_t *new_parent, const char *new_name);

vfs_node_t *vfs_get_root(void);
int vfs_replace_mount_root(const char *mountpoint, vfs_node_t *new_root, const char *device, const char *fs_name);
int vfs_get_mount_count(void);
vfs_mount_t *vfs_get_mount(int index);
vfs_mount_t *vfs_get_mount_for_node(vfs_node_t *node);
uint64_t vfs_get_mount_flags_for_node(vfs_node_t *node);
void vfs_list_mounts(void);

#endif
