#include "syscall_defs.h"
#include <lebirun/ramfs.h>
#include <lebirun/fs/ext4/ext4.h>
#include <lebirun/timekeeping.h>

#define AT_FDCWD -100
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_SYMLINK_FOLLOW   0x400
#define AT_EACCESS          0x200
#define AT_NO_AUTOMOUNT     0x800
#define AT_EMPTY_PATH       0x1000
#define RENAME_NOREPLACE    VFS_RENAME_NOREPLACE
#define RENAME_EXCHANGE     2
#define UTIME_NOW  1073741823L
#define UTIME_OMIT 1073741822L

typedef struct {
    long tv_sec;
    long tv_nsec;
} at_timespec_t;

static int resolve_at_path_alloc(int dirfd, const char *pathname, int allow_empty,
                                 char **result) {
    char *input;
    char *base;
    char *path;
    task_fd_t *fd;
    vfs_node_t *node;
    size_t base_length;
    size_t input_length;
    int locked;
    int error;

    input = copy_string_from_user_alloc_len(pathname, &input_length);
    if (!input) return -EFAULT;
    if (!input_length && !allow_empty) {
        kfree(input);
        return -ENOENT;
    }
    if (input[0] == '/' || !input_length) {
        *result = input;
        return 0;
    }
    if (dirfd == AT_FDCWD) {
        *result = task_cwd_path(current_task, input);
        kfree(input);
        return *result ? 0 : -ENOMEM;
    }

    base = NULL;
    error = -EBADF;
    locked = task_fd_lock(current_task);
    fd = task_fd_get(current_task, dirfd);
    if (fd) {
        node = fd->node;
        if (!node || VFS_GET_TYPE(node->flags) != VFS_DIRECTORY)
            error = -ENOTDIR;
        else {
            base = vfs_get_path_alloc(node);
            error = -ENOMEM;
        }
    }
    task_fd_unlock(locked);
    if (!base) {
        kfree(input);
        return error;
    }
    base_length = strlen(base);
    if (base_length > SIZE_MAX - input_length - 2) {
        kfree(base);
        kfree(input);
        return -ENAMETOOLONG;
    }
    path = kmalloc(base_length + input_length + 2);
    if (path) {
        memcpy(path, base, base_length);
        if (!base_length || path[base_length - 1] != '/') path[base_length++] = '/';
        memcpy(path + base_length, input, input_length + 1);
    }
    kfree(base);
    kfree(input);
    *result = path;
    return path ? 0 : -ENOMEM;
}

static int split_at_path_alloc(const char *path, char **parent_out,
                               char **name_out) {
    int r;

    r = vfs_split_path_alloc(path, parent_out, name_out);
    if (r == -2) return -ENOMEM;
    if (r != 0) return -EINVAL;
    return 0;
}

int vfs_dir_write_check(vfs_node_t *dir, const char *name) {
    vfs_node_t *target;
    int r;

    r = vfs_check_perm(dir, VFS_PERM_WRITE | VFS_PERM_EXEC);
    if (r < 0 || !(dir->mask & 01000) || current_task->euid == 0 ||
        current_task->euid == dir->uid)
        return r;
    target = vfs_finddir(dir, name);
    if (!target) return 0;
    r = target->uid == current_task->euid ? 0 : -EPERM;
    vfs_release(target);
    return r;
}

static vfs_node_t *at_fd_node(int dirfd) {
    task_fd_t *fd;
    vfs_node_t *node;
    int locked;

    locked = task_fd_lock(current_task);
    fd = task_fd_get(current_task, dirfd);
    node = fd ? fd->node : NULL;
    if (node) vfs_open(node, 0);
    task_fd_unlock(locked);
    return node;
}

int syscall_openat(int dirfd, const char *pathname, int flags, int mode) {
    char *path;
    int result;

    result = resolve_at_path_alloc(dirfd, pathname, 0, &path);
    if (result < 0) return result;
    return syscall_vfs_open_resolved(path, flags, mode);
}
int syscall_mkdirat(int dirfd, const char *pathname, int mode) {
    char *path;
    char *parent_path;
    size_t length;
    char *dirname;
    vfs_node_t *parent;
    int result;

    result = resolve_at_path_alloc(dirfd, pathname, 0, &path);
    if (result < 0) return result;
    if (!current_task) {
        kfree(path);
        return -ESRCH;
    }
    length = strlen(path);
    while (length > 1 && path[length - 1] == '/') path[--length] = '\0';
    result = split_at_path_alloc(path, &parent_path, &dirname);
    kfree(path);
    if (result != 0) return result;
    parent = vfs_namei(parent_path);
    kfree(parent_path);
    if (!parent) {
        kfree(dirname);
        return -ENOENT;
    }
    if (vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY) {
        vfs_release(parent);
        kfree(dirname);
        return -EROFS;
    }
    result = vfs_check_perm(parent, VFS_PERM_WRITE | VFS_PERM_EXEC);
    if (result != 0) {
        vfs_release(parent);
        kfree(dirname);
        return result;
    }
    result = vfs_mkdir(parent, dirname,
                       (uint64_t)mode & ~current_task->creation_mask);
    vfs_release(parent);
    kfree(dirname);
    return result;
}

static int sys_mknodat(int dirfd, const char *pathname, int mode,
                       uint64_t device) {
    char *parent_path;
    char *name;
    char *path;
    vfs_node_t *parent;
    vfs_node_t *existing;
    int type;
    int result;

    (void)device;
    result = resolve_at_path_alloc(dirfd, pathname, 0, &path);
    if (result < 0) return result;
    existing = vfs_namei_nofollow(path);
    if (existing) {
        vfs_release(existing);
        kfree(path);
        return -EEXIST;
    }
    result = split_at_path_alloc(path, &parent_path, &name);
    kfree(path);
    if (result != 0) return result;
    parent = vfs_namei(parent_path);
    kfree(parent_path);
    if (!parent) {
        kfree(name);
        return -ENOENT;
    }
    if (vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY) {
        vfs_release(parent);
        kfree(name);
        return -EROFS;
    }
    result = vfs_check_perm(parent, VFS_PERM_WRITE | VFS_PERM_EXEC);
    if (result != 0) {
        vfs_release(parent);
        kfree(name);
        return result;
    }
    type = mode & S_IFMT;
    if (type == 0 || type == S_IFREG) {
        result = vfs_create(parent, name,
                            (((uint64_t)mode & 07777) &
                             ~current_task->creation_mask) | VFS_CREATE_EXCL);
    } else if (type == S_IFIFO) {
        result = vfs_mknod(parent, name,
                           S_IFIFO | (((uint64_t)mode & 07777) &
                           ~current_task->creation_mask));
    } else if (type == S_IFCHR || type == S_IFBLK) {
        vfs_release(parent);
        kfree(name);
        return -EPERM;
    } else {
        vfs_release(parent);
        kfree(name);
        return -EINVAL;
    }
    vfs_release(parent);
    kfree(name);
    return ramfs_err_to_errno(result);
}

int syscall_fchownat(int dirfd, const char *pathname, int owner,
                        int group, int flags) {
    char *path;
    vfs_node_t *node;
    uint64_t uid;
    uint64_t gid;
    int empty_fd;
    int result;

    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    if (!current_task) return -ESRCH;
    path = NULL;
    if (pathname || !(flags & AT_EMPTY_PATH)) {
        result = resolve_at_path_alloc(dirfd, pathname, flags & AT_EMPTY_PATH, &path);
        if (result < 0) return result;
    }

    if (current_task->euid != 0) {
        kfree(path);
        return -EPERM;
    }

    empty_fd = (!path || !*path) && dirfd != AT_FDCWD;
    if (empty_fd)
        node = at_fd_node(dirfd);
    else
        node = vfs_namei_error(path && *path ? path : ".",
                               !(flags & AT_SYMLINK_NOFOLLOW), &result);
    kfree(path);
    if (!node) return empty_fd ? -EBADF : result;
    if (vfs_get_mount_flags_for_node(node) & VFS_MS_RDONLY) {
        result = -EROFS;
        goto out;
    }

    uid = owner == -1 ? node->uid : (uint64_t)(uint32_t)owner;
    gid = group == -1 ? node->gid : (uint64_t)(uint32_t)group;
    if (node->ops && node->ops->chown) {
        result = node->ops->chown(node, uid, gid);
    } else {
        node->uid = uid;
        node->gid = gid;
        result = 0;
    }
out:
    if (empty_fd) vfs_close(node);
    else vfs_release(node);
    return result;
}

static int sys_unlinkat(int dirfd, const char *pathname, int flags) {
    char *path;
    char *parent_path;
    size_t length;
    char *filename;
    int r;
    vfs_node_t *parent;

    if (flags & ~AT_REMOVEDIR) return -EINVAL;
    r = resolve_at_path_alloc(dirfd, pathname, 0, &path);
    if (r < 0) return r;
    if (!current_task) {
        kfree(path);
        return -ESRCH;
    }
    length = strlen(path);
    if (!(flags & AT_REMOVEDIR) && path[length - 1] == '/') {
        kfree(path);
        return -ENOTDIR;
    }
    while (length > 1 && path[length - 1] == '/') path[--length] = '\0';
    r = split_at_path_alloc(path, &parent_path, &filename);
    kfree(path);
    if (r != 0) return r;

    parent = vfs_namei(parent_path);
    kfree(parent_path);
    if (!parent) {
        kfree(filename);
        return -ENOENT;
    }

    r = vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY ? -EROFS :
        vfs_dir_write_check(parent, filename);
    if (r < 0) {
        vfs_release(parent);
        kfree(filename);
        return r;
    }

    r = vfs_unlink_checked(parent, filename, (flags & AT_REMOVEDIR) != 0);
    vfs_release(parent);
    kfree(filename);
    return r;
}

static int sys_rmdir(const char *pathname, const char *unused1, int unused2) {
    (void)unused1; (void)unused2;
    return sys_unlinkat(AT_FDCWD, pathname, AT_REMOVEDIR);
}

static int renameat_flags(int olddirfd, const char *oldpath, int newdirfd,
                          const char *newpath, unsigned int flags) {
    char *old_path;
    char *new_path;
    char *old_parent_path;
    char *new_parent_path;
    char *old_name;
    char *new_name;
    vfs_node_t *old_parent;
    vfs_node_t *new_parent;
    int result;

    result = resolve_at_path_alloc(olddirfd, oldpath, 0, &old_path);
    if (result < 0) return result;
    result = resolve_at_path_alloc(newdirfd, newpath, 0, &new_path);
    if (result < 0) {
        kfree(old_path);
        return result;
    }
    result = split_at_path_alloc(old_path, &old_parent_path, &old_name);
    kfree(old_path);
    if (result != 0) {
        kfree(new_path);
        return result;
    }
    result = split_at_path_alloc(new_path, &new_parent_path, &new_name);
    kfree(new_path);
    if (result != 0) {
        kfree(old_parent_path);
        kfree(old_name);
        return result;
    }

    old_parent = vfs_namei(old_parent_path);
    if (old_parent) vfs_open(old_parent, 0);
    new_parent = vfs_namei(new_parent_path);
    if (new_parent) vfs_open(new_parent, 0);
    kfree(old_parent_path);
    kfree(new_parent_path);
    if (!old_parent || !new_parent) {
        result = -ENOENT;
    } else if ((vfs_get_mount_flags_for_node(old_parent) |
                vfs_get_mount_flags_for_node(new_parent)) & VFS_MS_RDONLY) {
        result = -EROFS;
    } else {
        result = vfs_dir_write_check(old_parent, old_name);
        if (!result) result = vfs_dir_write_check(new_parent, new_name);
        if (!result) {
            if (flags & RENAME_EXCHANGE)
                result = vfs_exchange(old_parent, old_name, new_parent, new_name);
            else
                result = vfs_rename(old_parent, old_name, new_parent, new_name, flags);
        }
    }
    vfs_close(old_parent);
    vfs_close(new_parent);
    kfree(old_name);
    kfree(new_name);
    return result;
}

int syscall_renameat(int olddirfd, const char *oldpath, int newdirfd,
                     const char *newpath) {
    return renameat_flags(olddirfd, oldpath, newdirfd, newpath, 0);
}

int syscall_linkat(int olddirfd, const char *oldpath, int newdirfd,
                   const char *newpath, int flags) {
    char *parent_path;
    char *name;
    char *old_path;
    char *new_path;
    vfs_node_t *source;
    vfs_node_t *parent;
    int result;

    if (flags & ~AT_SYMLINK_FOLLOW) return -EINVAL;
    result = resolve_at_path_alloc(olddirfd, oldpath, 0, &old_path);
    if (result < 0) return result;
    result = resolve_at_path_alloc(newdirfd, newpath, 0, &new_path);
    if (result < 0) {
        kfree(old_path);
        return result;
    }
    source = vfs_namei_error(old_path, flags & AT_SYMLINK_FOLLOW, &result);
    kfree(old_path);
    if (!source) {
        kfree(new_path);
        return result;
    }
    vfs_open(source, 0);
    result = split_at_path_alloc(new_path, &parent_path, &name);
    kfree(new_path);
    if (result < 0) goto out_source;

    parent = vfs_namei_error(parent_path, 1, &result);
    kfree(parent_path);
    if (parent) {
        if (VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY)
            result = -ENOTDIR;
        else if (VFS_GET_TYPE(source->flags) == VFS_DIRECTORY)
            result = -EPERM;
        else if (vfs_get_mount_for_node(source) != vfs_get_mount_for_node(parent))
            result = -EXDEV;
        else if (vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY)
            result = -EROFS;
        else
            result = vfs_check_perm(parent, VFS_PERM_WRITE | VFS_PERM_EXEC);
        if (!result) {
            result = ramfs_link_node(source, parent, name);
            if (result == RAMFS_ERR_INVAL)
                result = ext4_vfs_link_node(source, parent, name);
            else
                result = ramfs_err_to_errno(result);
        }
        vfs_release(parent);
    }
    kfree(name);
out_source:
    vfs_close(source);
    return result;
}

int syscall_symlinkat(uint64_t target_ptr, const char *newdirfd_ptr,
                      uint64_t linkpath) {
    char *parent_path;
    char *name;
    char *link_path;
    char *target;
    vfs_node_t *parent;
    int newdirfd;
    int ret;

    newdirfd = (int)(uintptr_t)newdirfd_ptr;

    target = copy_string_from_user_alloc((const char *)(uintptr_t)target_ptr);
    if (!target) return -EFAULT;

    if (!*target) {
        kfree(target);
        return -ENOENT;
    }
    ret = resolve_at_path_alloc(newdirfd, (const char *)(uintptr_t)linkpath,
                                0, &link_path);
    if (ret < 0) {
        kfree(target);
        return ret;
    }
    ret = split_at_path_alloc(link_path, &parent_path, &name);
    if (ret != 0) {
        kfree(link_path);
        kfree(target);
        return ret;
    }
    parent = vfs_namei(parent_path);
    kfree(parent_path);
    if (!parent) {
        kfree(name);
        kfree(link_path);
        kfree(target);
        return -ENOENT;
    }
    ret = vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY ? -EROFS :
          vfs_check_perm(parent, VFS_PERM_WRITE | VFS_PERM_EXEC);
    if (ret < 0) {
        vfs_release(parent);
        kfree(name);
        kfree(link_path);
        kfree(target);
        return ret;
    }
    if (parent->ops && parent->ops->symlink) {
        ret = parent->ops->symlink(parent, name, target);
        vfs_release(parent);
        kfree(name);
        kfree(link_path);
        kfree(target);
        return ret;
    }
    ret = ext4_vfs_symlink_node(target, link_path, 0);
    if (ret == 0) {
        vfs_release(parent);
        kfree(name);
        kfree(link_path);
        kfree(target);
        return 0;
    }

    ret = ramfs_create_symlink_node(parent, name, target, 0777);
    vfs_release(parent);
    kfree(name);
    kfree(link_path);
    kfree(target);
    if (ret == 0) return 0;
    if (ret == RAMFS_ERR_EXIST) return -EEXIST;
    if (ret == RAMFS_ERR_NOENT) return -ENOENT;
    if (ret == RAMFS_ERR_NOSPC) return -ENOSPC;
    if (ret == RAMFS_ERR_NOMEM) return -ENOMEM;
    return -EIO;
}

int syscall_readlinkat(int dirfd, const char *pathname, uint64_t buf_ptr,
                       uint64_t buf_size) {
    char *path;
    uint8_t *kbuf;
    uint64_t n;
    uint64_t got;
    vfs_node_t *node;
    int error;

    if ((int64_t)buf_size <= 0) return -EINVAL;
    error = resolve_at_path_alloc(dirfd, pathname, 0, &path);
    if (error < 0) return error;
    node = vfs_namei_nofollow(path);
    kfree(path);
    if (!node) return -ENOENT;
    if (VFS_GET_TYPE(node->flags) != VFS_SYMLINK) {
        vfs_release(node);
        return -EINVAL;
    }

    n = node->length;
    if (n > buf_size) n = buf_size;
    if (!(kbuf = (uint8_t *)kmalloc(n ? n : 1))) {
        vfs_release(node);
        return -ENOMEM;
    }
    got = vfs_read(node, 0, n, kbuf);
    vfs_release(node);
    if (got > n) {
        kfree(kbuf);
        return -EIO;
    }
    n = got;
    if (n && copy_to_user((void *)(uintptr_t)buf_ptr, kbuf, n) < 0) {
        kfree(kbuf);
        return -EFAULT;
    }
    kfree(kbuf);
    return (int)n;
}

int syscall_fchmodat2(int dirfd, const char *pathname, int mode, int flags) {
    char *path;
    vfs_node_t *node;
    int result;
    int fd_node;

    if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) return -EINVAL;
    if (!current_task) return -ESRCH;
    path = NULL;
    if (pathname || !(flags & AT_EMPTY_PATH)) {
        result = resolve_at_path_alloc(dirfd, pathname, flags & AT_EMPTY_PATH, &path);
        if (result < 0) return result;
    }
    fd_node = (!path || !*path) && dirfd != AT_FDCWD;
    node = fd_node ? at_fd_node(dirfd) :
        vfs_namei_error(path && *path ? path : ".", !(flags & AT_SYMLINK_NOFOLLOW), &result);
    kfree(path);
    if (!node) return fd_node ? -EBADF : result;
    if (VFS_GET_TYPE(node->flags) == VFS_SYMLINK)
        result = -EOPNOTSUPP;
    else if (vfs_get_mount_flags_for_node(node) & VFS_MS_RDONLY)
        result = -EROFS;
    else if (current_task->euid != 0 && current_task->euid != node->uid)
        result = -EPERM;
    else if (node->ops && node->ops->chmod)
        result = node->ops->chmod(node, (uint64_t)mode & 07777);
    else {
        node->mask = (uint64_t)mode & 07777;
        result = 0;
    }
    if (fd_node) vfs_close(node);
    else vfs_release(node);
    return result;
}

static int sys_fchmodat(int dirfd, const char *pathname, int mode) {
    return syscall_fchmodat2(dirfd, pathname, mode, 0);
}

static int sys_faccessat2(int dirfd, const char *pathname, int mode, int flags) {
    char *path;
    vfs_node_t *node;
    int result;
    int fd_node;
    int real_ids;
    uint64_t uid;

    if ((mode & ~7) || (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW | AT_EACCESS)))
        return -EINVAL;
    if (!current_task) return -ESRCH;
    result = resolve_at_path_alloc(dirfd, pathname, flags & AT_EMPTY_PATH, &path);
    if (result < 0) return result;

    real_ids = !(flags & AT_EACCESS);
    fd_node = !*path && dirfd != AT_FDCWD;
    node = fd_node ? at_fd_node(dirfd) :
        vfs_namei_access(*path ? path : ".", !(flags & AT_SYMLINK_NOFOLLOW),
                         real_ids, &result);
    kfree(path);
    if (!node) return fd_node ? -EBADF : result;

    uid = real_ids ? current_task->uid : current_task->euid;
    if ((mode & VFS_PERM_WRITE) && (vfs_get_mount_flags_for_node(node) & VFS_MS_RDONLY))
        result = -EROFS;
    else if (uid == 0)
        result = (mode & VFS_PERM_EXEC) && VFS_GET_TYPE(node->flags) != VFS_DIRECTORY &&
                 !(node->mask & 0111) ? -EACCES : 0;
    else
        result = vfs_check_perm_ids(node, mode, real_ids);
    if (fd_node) vfs_close(node);
    else vfs_release(node);
    return result;
}

int syscall_faccessat(int dirfd, const char *pathname, int mode) {
    return sys_faccessat2(dirfd, pathname, mode, 0);
}

int vfs_stat_path(int dirfd, const char *pathname, struct kernel_stat *st,
                  int flags) {
    char *path;
    vfs_node_t *node;
    uint64_t perms;
    uint64_t mode;
    int error;

    if (!st) return -EFAULT;
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_EMPTY_PATH))
        return -EINVAL;
    if (!pathname && (flags & AT_EMPTY_PATH)) {
        if (dirfd != AT_FDCWD) return vfs_fd_stat(dirfd, st);
        path = NULL;
    } else {
        error = resolve_at_path_alloc(dirfd, pathname, flags & AT_EMPTY_PATH, &path);
        if (error < 0) return error;
    }
    if (path && !*path && dirfd != AT_FDCWD) {
        kfree(path);
        return vfs_fd_stat(dirfd, st);
    }
    node = vfs_namei_error(path && *path ? path : ".",
                           !(flags & AT_SYMLINK_NOFOLLOW), &error);
    kfree(path);
    if (!node) return error;

    memset(st, 0, sizeof(struct kernel_stat));
    
    st->st_dev = 1;
    st->st_ino = node->inode ? node->inode : 1;

    perms = 0;
    if (node->mask) {
        if ((node->mask & ~0x07u) == 0) {
            if (node->mask & VFS_PERM_READ) perms |= 0444;
            if (node->mask & VFS_PERM_WRITE) perms |= 0222;
            if (node->mask & VFS_PERM_EXEC) perms |= 0111;
        } else {
            perms = node->mask & 07777u;
        }
    }

    switch (VFS_GET_TYPE(node->flags)) {
        case VFS_DIRECTORY:   mode = S_IFDIR | perms; break;
        case VFS_SYMLINK:     mode = S_IFLNK | perms; break;
        case VFS_CHARDEVICE:  mode = S_IFCHR | perms; break;
        case VFS_BLOCKDEVICE: mode = S_IFBLK | perms; break;
        case VFS_PIPE:        mode = S_IFIFO | perms; break;
        case VFS_SOCKET:      mode = S_IFSOCK | perms; break;
        default:              mode = S_IFREG | perms; break;
    }
    
    st->st_mode = mode;
    st->st_uid = node->uid;
    st->st_gid = node->gid;
    st->st_rdev = 0;
    vfs_stat_usage(node, st);
    st->st_size = node->length;
    st->st_blksize = 4096;
    st->st_atim.tv_sec = node->atime;
    st->st_mtim.tv_sec = node->mtime;
    st->st_ctim.tv_sec = node->ctime;
    
    vfs_release(node);
    return 0;
}

int syscall_fstatat(int dirfd, const char *pathname, uint64_t statbuf,
                    int flags) {
    struct kernel_stat result;
    int error;

    if (!user_access_ok((void *)(uintptr_t)statbuf, sizeof(result),
                        UACCESS_WRITE)) return -EFAULT;
    user_access_end();
    error = vfs_stat_path(dirfd, pathname, &result, flags);
    if (error != 0) return error;
    if (copy_to_user((void *)(uintptr_t)statbuf, &result,
                     sizeof(result)) < 0) return -EFAULT;
    return 0;
}

static int sys_utimensat(int dirfd, const char *pathname,
                         const at_timespec_t *times, int flags) {
    char *path;
    char first;
    vfs_node_t *node;
    at_timespec_t requested[2];
    uint64_t now_ns;
    uint64_t now;
    uint64_t atime;
    uint64_t mtime;
    int explicit_time;
    int have_requested;
    int empty_path;
    int result;

    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    if (!current_task) return -ESRCH;
    have_requested = times != NULL;
    explicit_time = 0;
    if (have_requested) {
        if (copy_from_user(requested, times, sizeof(requested)) < 0)
            return -EFAULT;
        if (requested[0].tv_nsec == UTIME_OMIT && requested[1].tv_nsec == UTIME_OMIT)
            return 0;
        if ((requested[0].tv_nsec < 0 || requested[0].tv_nsec >= 1000000000L) &&
            requested[0].tv_nsec != UTIME_NOW && requested[0].tv_nsec != UTIME_OMIT)
            return -EINVAL;
        if ((requested[1].tv_nsec < 0 || requested[1].tv_nsec >= 1000000000L) &&
            requested[1].tv_nsec != UTIME_NOW && requested[1].tv_nsec != UTIME_OMIT)
            return -EINVAL;
        explicit_time = requested[0].tv_nsec != UTIME_NOW ||
                        requested[1].tv_nsec != UTIME_NOW;
        if ((requested[0].tv_nsec != UTIME_NOW &&
             requested[0].tv_nsec != UTIME_OMIT && requested[0].tv_sec < 0) ||
            (requested[1].tv_nsec != UTIME_NOW &&
             requested[1].tv_nsec != UTIME_OMIT && requested[1].tv_sec < 0))
            return -EOVERFLOW;
    }
    empty_path = !pathname;
    if (pathname && (flags & AT_EMPTY_PATH)) {
        if (copy_from_user(&first, pathname, 1) != 0) return -EFAULT;
        empty_path = (first == '\0');
    }
    if (empty_path && dirfd != AT_FDCWD) {
        node = at_fd_node(dirfd);
        if (!node) return -EBADF;
    } else if (empty_path) {
        if (!pathname && !(flags & AT_EMPTY_PATH)) return -EFAULT;
        node = vfs_namei_error(".", 1, &result);
        if (!node) return result;
    } else {
        result = resolve_at_path_alloc(dirfd, pathname, 0, &path);
        if (result < 0) return result;
        node = vfs_namei_error(path, !(flags & AT_SYMLINK_NOFOLLOW), &result);
        kfree(path);
        if (!node) return result;
    }
    if (vfs_get_mount_flags_for_node(node) & VFS_MS_RDONLY) {
        result = -EROFS;
        goto out;
    }
    if (current_task && current_task->euid != 0 &&
        current_task->euid != node->uid) {
        if (explicit_time || vfs_check_perm(node, VFS_PERM_WRITE) != 0) {
            result = explicit_time ? -EPERM : -EACCES;
            goto out;
        }
    }
    if (timekeeping_get_ns(0, &now_ns) != 0) now_ns = 0;
    now = now_ns / 1000000000ULL;
    atime = node->atime;
    mtime = node->mtime;
    if (!have_requested) {
        atime = now;
        mtime = now;
    } else {
        if (requested[0].tv_nsec == UTIME_NOW) atime = now;
        else if (requested[0].tv_nsec != UTIME_OMIT)
            atime = (uint64_t)requested[0].tv_sec;
        if (requested[1].tv_nsec == UTIME_NOW) mtime = now;
        else if (requested[1].tv_nsec != UTIME_OMIT)
            mtime = (uint64_t)requested[1].tv_sec;
    }
    result = vfs_set_times(node, atime, mtime, now);
    if (result == -1) result = -EIO;
out:
    if (empty_path && dirfd != AT_FDCWD) vfs_close(node);
    else vfs_release(node);
    return result;
}

static int sys_renameat2(int olddirfd, const char *oldpath, int newdirfd,
                         const char *newpath, int flags) {
    if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE)) return -EINVAL;
    if ((flags & RENAME_NOREPLACE) && (flags & RENAME_EXCHANGE))
        return -EINVAL;
    return renameat_flags(olddirfd, oldpath, newdirfd, newpath, flags);
}

void syscalls_at_init(void) {
    syscall_table_set(SYSCALL_OPENAT, (void *)(syscall_openat));
    syscall_table_set(SYSCALL_MKDIRAT, (void *)(syscall_mkdirat));
    syscall_table_set(SYSCALL_MKNODAT, (void *)(sys_mknodat));
    syscall_table_set(SYSCALL_FCHOWNAT, (void *)(syscall_fchownat));
    syscall_table_set(SYSCALL_UNLINKAT, (void *)(sys_unlinkat));
    syscall_table_set(SYSCALL_RMDIR, (void *)(sys_rmdir));
    syscall_table_set(SYSCALL_RENAMEAT, (void *)(syscall_renameat));
    syscall_table_set(SYSCALL_LINKAT, (void *)(syscall_linkat));
    syscall_table_set(SYSCALL_SYMLINKAT, (void *)(syscall_symlinkat));
    syscall_table_set(SYSCALL_READLINKAT, (void *)(syscall_readlinkat));
    syscall_table_set(SYSCALL_FCHMODAT, (void *)(sys_fchmodat));
    syscall_table_set(SYSCALL_FACCESSAT, (void *)(syscall_faccessat));
    syscall_table_set(SYSCALL_FACCESSAT2, (void *)(sys_faccessat2));
    syscall_table_set(SYSCALL_FCHMODAT2, (void *)(syscall_fchmodat2));
    syscall_table_set(SYSCALL_FSTATAT, (void *)(syscall_fstatat));
    syscall_table_set(SYSCALL_UTIMENSAT, (void *)(sys_utimensat));
    syscall_table_set(SYSCALL_RENAMEAT2, (void *)(sys_renameat2));
}
