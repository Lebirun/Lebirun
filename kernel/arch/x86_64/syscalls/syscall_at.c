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

static void release_at_base(vfs_node_t **node) {
    vfs_unpin(*node);
}

static int resolve_at_path_alloc(int dirfd, const char *pathname, int allow_empty,
                                 char **result, vfs_node_t **base) {
    char *input;
    task_fd_t *fd;
    vfs_node_t *node;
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
    locked = task_fd_lock(current_task);
    fd = task_fd_get(current_task, dirfd);
    node = fd ? fd->node : NULL;
    error = !fd ? -EBADF : !node || VFS_GET_TYPE(node->flags) != VFS_DIRECTORY ?
            -ENOTDIR : 0;
    if (!error) vfs_pin(node);
    task_fd_unlock(locked);
    if (error) {
        kfree(input);
        return error;
    }
    *base = node;
    *result = input;
    return 0;
}

static int split_at_path_alloc(const char *path, char **parent_out,
                               char **name_out) {
    int r;

    r = vfs_split_path_alloc(path, parent_out, name_out);
    if (!r && !strchr(path, '/')) (*parent_out)[0] = '.';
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
    vfs_pin(node);
    task_fd_unlock(locked);
    return node;
}

int syscall_openat(int dirfd, const char *pathname, int flags, int mode) {
    char *path;
    vfs_node_t *base __attribute__((cleanup(release_at_base))) = NULL;
    int result;

    result = resolve_at_path_alloc(dirfd, pathname, 0, &path, &base);
    if (result < 0) return result;
    return syscall_vfs_open_resolved(base, path, flags, mode);
}
int syscall_mkdirat(int dirfd, const char *pathname, int mode) {
    char *path;
    vfs_node_t *base __attribute__((cleanup(release_at_base))) = NULL;
    char *parent_path;
    size_t length;
    char *dirname;
    vfs_node_t *parent;
    int result;

    result = resolve_at_path_alloc(dirfd, pathname, 0, &path, &base);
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
    parent = vfs_resolve_at(base, parent_path, 1, 0, &result);
    kfree(parent_path);
    if (!parent) {
        kfree(dirname);
        return result;
    }
    if (VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY) {
        vfs_unpin(parent);
        kfree(dirname);
        return -ENOTDIR;
    }
    if (vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY) {
        vfs_unpin(parent);
        kfree(dirname);
        return -EROFS;
    }
    result = vfs_check_perm(parent, VFS_PERM_WRITE | VFS_PERM_EXEC);
    if (result != 0) {
        vfs_unpin(parent);
        kfree(dirname);
        return result;
    }
    result = vfs_mkdir(parent, dirname,
                       (uint64_t)mode & ~current_task->creation_mask);
    vfs_unpin(parent);
    kfree(dirname);
    return result;
}

static int sys_mknodat(int dirfd, const char *pathname, int mode,
                       uint64_t device) {
    char *parent_path;
    char *name;
    char *path;
    vfs_node_t *base __attribute__((cleanup(release_at_base))) = NULL;
    vfs_node_t *parent;
    vfs_node_t *existing;
    int type;
    int result;

    (void)device;
    result = resolve_at_path_alloc(dirfd, pathname, 0, &path, &base);
    if (result < 0) return result;
    existing = vfs_resolve_at(base, path, 0, 0, &result);
    if (existing) {
        vfs_unpin(existing);
        kfree(path);
        return -EEXIST;
    }
    result = split_at_path_alloc(path, &parent_path, &name);
    kfree(path);
    if (result != 0) return result;
    parent = vfs_resolve_at(base, parent_path, 1, 0, &result);
    kfree(parent_path);
    if (!parent) {
        kfree(name);
        return result;
    }
    if (VFS_GET_TYPE(parent->flags) != VFS_DIRECTORY) {
        vfs_unpin(parent);
        kfree(name);
        return -ENOTDIR;
    }
    if (vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY) {
        vfs_unpin(parent);
        kfree(name);
        return -EROFS;
    }
    result = vfs_check_perm(parent, VFS_PERM_WRITE | VFS_PERM_EXEC);
    if (result != 0) {
        vfs_unpin(parent);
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
        vfs_unpin(parent);
        kfree(name);
        return -EPERM;
    } else {
        vfs_unpin(parent);
        kfree(name);
        return -EINVAL;
    }
    vfs_unpin(parent);
    kfree(name);
    return ramfs_err_to_errno(result);
}

int syscall_fchownat(int dirfd, const char *pathname, int owner,
                        int group, int flags) {
    char *path;
    vfs_node_t *base __attribute__((cleanup(release_at_base))) = NULL;
    vfs_node_t *node;
    uint64_t uid;
    uint64_t gid;
    int empty_fd;
    int result;
    int i;

    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    if (!current_task) return -ESRCH;
    path = NULL;
    if (pathname || !(flags & AT_EMPTY_PATH)) {
        result = resolve_at_path_alloc(dirfd, pathname, flags & AT_EMPTY_PATH, &path, &base);
        if (result < 0) return result;
    }

    empty_fd = (!path || !*path) && dirfd != AT_FDCWD;
    if (empty_fd)
        node = at_fd_node(dirfd);
    else
        node = vfs_resolve_at(base, path && *path ? path : ".",
                              !(flags & AT_SYMLINK_NOFOLLOW), 0, &result);
    kfree(path);
    if (!node) return empty_fd ? -EBADF : result;
    if (vfs_get_mount_flags_for_node(node) & VFS_MS_RDONLY) {
        result = -EROFS;
        goto out;
    }

    uid = owner == -1 ? node->uid : (uint64_t)(uint32_t)owner;
    gid = group == -1 ? node->gid : (uint64_t)(uint32_t)group;
    if (current_task->euid != 0) {
        result = -EPERM;
        if (current_task->euid != node->uid || uid != node->uid) goto out;
        if (gid != node->gid && gid != current_task->egid) {
            for (i = 0; i < current_task->ngroups; i++) {
                if (current_task->groups[i] == gid) break;
            }
            if (i == current_task->ngroups) goto out;
        }
    }
    if (node->ops && node->ops->chown) {
        result = node->ops->chown(node, uid, gid);
    } else {
        node->uid = uid;
        node->gid = gid;
        result = 0;
    }
out:
    vfs_unpin(node);
    return result;
}

static int sys_unlinkat(int dirfd, const char *pathname, int flags) {
    char *path;
    vfs_node_t *base __attribute__((cleanup(release_at_base))) = NULL;
    char *parent_path;
    size_t length;
    char *filename;
    int r;
    vfs_node_t *parent;

    if (flags & ~AT_REMOVEDIR) return -EINVAL;
    r = resolve_at_path_alloc(dirfd, pathname, 0, &path, &base);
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

    parent = vfs_resolve_at(base, parent_path, 1, 0, &r);
    kfree(parent_path);
    if (!parent) {
        kfree(filename);
        return r;
    }

    r = vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY ? -EROFS :
        vfs_dir_write_check(parent, filename);
    if (r < 0) {
        vfs_unpin(parent);
        kfree(filename);
        return r;
    }

    r = vfs_unlink_checked(parent, filename, (flags & AT_REMOVEDIR) != 0);
    vfs_unpin(parent);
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
    vfs_node_t *old_base __attribute__((cleanup(release_at_base))) = NULL;
    vfs_node_t *new_base __attribute__((cleanup(release_at_base))) = NULL;
    char *old_parent_path;
    char *new_parent_path;
    char *old_name;
    char *new_name;
    vfs_node_t *old_parent;
    vfs_node_t *new_parent;
    int result;

    result = resolve_at_path_alloc(olddirfd, oldpath, 0, &old_path, &old_base);
    if (result < 0) return result;
    result = resolve_at_path_alloc(newdirfd, newpath, 0, &new_path, &new_base);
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

    old_parent = vfs_resolve_at(old_base, old_parent_path, 1, 0, &result);
    new_parent = old_parent ?
                 vfs_resolve_at(new_base, new_parent_path, 1, 0, &result) : NULL;
    kfree(old_parent_path);
    kfree(new_parent_path);
    if (!old_parent || !new_parent) goto out;
    if (VFS_GET_TYPE(old_parent->flags) != VFS_DIRECTORY ||
        VFS_GET_TYPE(new_parent->flags) != VFS_DIRECTORY) {
        result = -ENOTDIR;
        goto out;
    }
    if ((vfs_get_mount_flags_for_node(old_parent) |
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
out:
    vfs_unpin(old_parent);
    vfs_unpin(new_parent);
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
    vfs_node_t *old_base __attribute__((cleanup(release_at_base))) = NULL;
    vfs_node_t *new_base __attribute__((cleanup(release_at_base))) = NULL;
    vfs_node_t *source;
    vfs_node_t *parent;
    int result;

    if (flags & ~AT_SYMLINK_FOLLOW) return -EINVAL;
    result = resolve_at_path_alloc(olddirfd, oldpath, 0, &old_path, &old_base);
    if (result < 0) return result;
    result = resolve_at_path_alloc(newdirfd, newpath, 0, &new_path, &new_base);
    if (result < 0) {
        kfree(old_path);
        return result;
    }
    source = vfs_resolve_at(old_base, old_path, flags & AT_SYMLINK_FOLLOW, 0, &result);
    kfree(old_path);
    if (!source) {
        kfree(new_path);
        return result;
    }
    result = split_at_path_alloc(new_path, &parent_path, &name);
    kfree(new_path);
    if (result < 0) goto out_source;

    parent = vfs_resolve_at(new_base, parent_path, 1, 0, &result);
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
        vfs_unpin(parent);
    }
    kfree(name);
out_source:
    vfs_unpin(source);
    return result;
}

int syscall_symlinkat(uint64_t target_ptr, const char *newdirfd_ptr,
                      uint64_t linkpath) {
    char *parent_path;
    char *name;
    char *link_path;
    vfs_node_t *base __attribute__((cleanup(release_at_base))) = NULL;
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
                                0, &link_path, &base);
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
    parent = vfs_resolve_at(base, parent_path, 1, 0, &ret);
    kfree(parent_path);
    if (!parent) {
        kfree(name);
        kfree(link_path);
        kfree(target);
        return ret;
    }
    ret = vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY ? -EROFS :
          vfs_check_perm(parent, VFS_PERM_WRITE | VFS_PERM_EXEC);
    if (ret < 0) {
        vfs_unpin(parent);
        kfree(name);
        kfree(link_path);
        kfree(target);
        return ret;
    }
    if (parent->ops && parent->ops->symlink) {
        ret = parent->ops->symlink(parent, name, target);
        vfs_unpin(parent);
        kfree(name);
        kfree(link_path);
        kfree(target);
        return ret;
    }
    ret = ext4_vfs_symlink_node(parent, name, target);
    if (ret != -EOPNOTSUPP) {
        vfs_unpin(parent);
        kfree(name);
        kfree(link_path);
        kfree(target);
        return ret;
    }
    ret = ramfs_create_symlink_node(parent, name, target, 0777);
    vfs_unpin(parent);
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
    vfs_node_t *base __attribute__((cleanup(release_at_base))) = NULL;
    uint8_t *kbuf;
    uint64_t n;
    uint64_t got;
    vfs_node_t *node;
    int error;
    int by_fd;

    if ((int64_t)buf_size <= 0) return -EINVAL;
    error = resolve_at_path_alloc(dirfd, pathname, 1, &path, &base);
    if (error < 0) return error;
    by_fd = !*path;
    if (by_fd) {
        node = dirfd != AT_FDCWD ? at_fd_node(dirfd) : NULL;
        error = dirfd == AT_FDCWD ? -ENOENT : -EBADF;
    } else {
        node = vfs_resolve_at(base, path, 0, 0, &error);
    }
    kfree(path);
    if (!node) return error;
    if (VFS_GET_TYPE(node->flags) != VFS_SYMLINK) {
        vfs_unpin(node);
        return -EINVAL;
    }

    n = node->length;
    if (n > buf_size) n = buf_size;
    if (!(kbuf = (uint8_t *)kmalloc(n ? n : 1))) {
        vfs_unpin(node);
        return -ENOMEM;
    }
    got = vfs_read(node, 0, n, kbuf);
    vfs_unpin(node);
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
    vfs_node_t *base __attribute__((cleanup(release_at_base))) = NULL;
    vfs_node_t *node;
    int result;
    int fd_node;

    if (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) return -EINVAL;
    if (!current_task) return -ESRCH;
    path = NULL;
    if (pathname || !(flags & AT_EMPTY_PATH)) {
        result = resolve_at_path_alloc(dirfd, pathname, flags & AT_EMPTY_PATH, &path, &base);
        if (result < 0) return result;
    }
    fd_node = (!path || !*path) && dirfd != AT_FDCWD;
    node = fd_node ? at_fd_node(dirfd) :
        vfs_resolve_at(base, path && *path ? path : ".", !(flags & AT_SYMLINK_NOFOLLOW), 0, &result);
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
    vfs_unpin(node);
    return result;
}

static int sys_fchmodat(int dirfd, const char *pathname, int mode) {
    return syscall_fchmodat2(dirfd, pathname, mode, 0);
}

static int sys_faccessat2(int dirfd, const char *pathname, int mode, int flags) {
    char *path;
    vfs_node_t *base __attribute__((cleanup(release_at_base))) = NULL;
    vfs_node_t *node;
    int result;
    int fd_node;
    int real_ids;
    uint64_t uid;

    if ((mode & ~7) || (flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW | AT_EACCESS)))
        return -EINVAL;
    if (!current_task) return -ESRCH;
    result = resolve_at_path_alloc(dirfd, pathname, flags & AT_EMPTY_PATH, &path, &base);
    if (result < 0) return result;

    real_ids = !(flags & AT_EACCESS);
    fd_node = !*path && dirfd != AT_FDCWD;
    node = fd_node ? at_fd_node(dirfd) :
        vfs_resolve_at(base, *path ? path : ".", !(flags & AT_SYMLINK_NOFOLLOW),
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
    vfs_unpin(node);
    return result;
}

int syscall_faccessat(int dirfd, const char *pathname, int mode) {
    return sys_faccessat2(dirfd, pathname, mode, 0);
}

int vfs_stat_path(int dirfd, const char *pathname, struct kernel_stat *st,
                  int flags) {
    char *path;
    vfs_node_t *base __attribute__((cleanup(release_at_base))) = NULL;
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
        error = resolve_at_path_alloc(dirfd, pathname, flags & AT_EMPTY_PATH, &path, &base);
        if (error < 0) return error;
    }
    if (path && !*path && dirfd != AT_FDCWD) {
        kfree(path);
        return vfs_fd_stat(dirfd, st);
    }
    node = vfs_resolve_at(base, path && *path ? path : ".",
                          !(flags & AT_SYMLINK_NOFOLLOW), 0, &error);
    kfree(path);
    if (!node) return error;

    memset(st, 0, sizeof(struct kernel_stat));
    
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
    st->st_atim.tv_nsec = node->atime_nsec;
    st->st_mtim.tv_sec = node->mtime;
    st->st_mtim.tv_nsec = node->mtime_nsec;
    st->st_ctim.tv_sec = node->ctime;
    st->st_ctim.tv_nsec = node->ctime_nsec;
    
    vfs_unpin(node);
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
    vfs_node_t *base __attribute__((cleanup(release_at_base))) = NULL;
    char first;
    vfs_node_t *node;
    at_timespec_t requested[2];
    uint64_t now_ns;
    vfs_time_t timestamps[3];
    int i;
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
        node = vfs_resolve_at(NULL, ".", 1, 0, &result);
        if (!node) return result;
    } else {
        result = resolve_at_path_alloc(dirfd, pathname, 0, &path, &base);
        if (result < 0) return result;
        node = vfs_resolve_at(base, path, !(flags & AT_SYMLINK_NOFOLLOW), 0, &result);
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
    timestamps[2].sec = now_ns / 1000000000ULL;
    timestamps[2].nsec = now_ns % 1000000000ULL;
    for (i = 0; i < 2; i++) {
        if (!have_requested || requested[i].tv_nsec == UTIME_NOW) {
            timestamps[i] = timestamps[2];
        } else {
            timestamps[i].sec = requested[i].tv_sec;
            timestamps[i].nsec = requested[i].tv_nsec == UTIME_OMIT ?
                                 VFS_TIME_OMIT : (uint32_t)requested[i].tv_nsec;
        }
    }
    result = vfs_set_times(node, timestamps);
    if (result == -1) result = -EIO;
out:
    vfs_unpin(node);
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
