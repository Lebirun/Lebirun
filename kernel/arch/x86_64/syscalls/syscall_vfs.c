#include "syscall_defs.h"
#include <lebirun/inotify.h>
#include <lebirun/creds.h>
#include <lebirun/ramfs.h>
#include <lebirun/squashfs.h>
#include <lebirun/fs/ext4/ext4.h>
#include <lebirun/mem_map.h>
#include <lebirun/pty.h>
#include <lebirun/evdev.h>

extern int is_socket_fd(int fd);
extern int socket_close_fd(int fd);
extern void socket_close_range(unsigned int first, unsigned int last,
                               int cloexec);
extern void file_locks_release_process_node(pid_t owner, vfs_node_t *node);

#define VFS_BLOCK_IO_CHUNK 65536

typedef struct named_pipe {
    pipe_t pipe;
    struct named_pipe *next;
    uint64_t reader_opens;
    uint64_t writer_opens;
} named_pipe_t;

static named_pipe_t *named_pipe_head;
static spinlock_t named_pipe_lock;

static int pipe_named_open(vfs_node_t *node, int type, int nonblocking,
                           pipe_t **result, uint64_t *writer_opens) {
    named_pipe_t *entry;
    named_pipe_t *created;
    pipe_t *pipe;
    uint64_t *peer_opens;
    uint64_t opens;
    uint64_t flags;
    wait_queue_t *queue;
    int wait;

    created = NULL;
    for (;;) {
        spin_lock(&named_pipe_lock);
        for (entry = named_pipe_head; entry; entry = entry->next) {
            if (entry->pipe.named_node == node) break;
        }
        if (entry) break;
        if (type == FD_TYPE_PIPE_W && nonblocking) {
            spin_unlock(&named_pipe_lock);
            return -ENXIO;
        }
        if (created) {
            entry = created;
            created = NULL;
            entry->next = named_pipe_head;
            named_pipe_head = entry;
            break;
        }
        spin_unlock(&named_pipe_lock);
        created = kmalloc(sizeof(*created));
        if (!created) return -ENOMEM;
        memset(created, 0, sizeof(*created));
        waitq_init(&created->pipe.read_waitq);
        waitq_init(&created->pipe.write_waitq);
        spinlock_init(&created->pipe.lock);
        created->pipe.named_node = node;
        vfs_open(node, 0);
    }

    pipe = &entry->pipe;
    flags = pipe_lock_irqsave(pipe);
    if (type == FD_TYPE_PIPE_W && nonblocking && !pipe->readers) {
        pipe_unlock_irqrestore(pipe, flags);
        spin_unlock(&named_pipe_lock);
        return -ENXIO;
    }
    wait = !nonblocking &&
           ((type == FD_TYPE_PIPE_R && !pipe->writers) ||
            (type == FD_TYPE_PIPE_W && !pipe->readers));
    peer_opens = type == FD_TYPE_PIPE_R ? &entry->writer_opens : &entry->reader_opens;
    opens = *peer_opens;
    *writer_opens = entry->writer_opens - (pipe->writers > 0);
    if (type != FD_TYPE_PIPE_W) {
        pipe->readers++;
        entry->reader_opens++;
        waitq_wake_all(&pipe->write_waitq);
    }
    if (type != FD_TYPE_PIPE_R) {
        pipe->writers++;
        entry->writer_opens++;
        waitq_wake_all(&pipe->read_waitq);
    }
    pipe_unlock_irqrestore(pipe, flags);
    spin_unlock(&named_pipe_lock);
    if (created) {
        vfs_close(node);
        kfree(created);
    }
    descriptor_ready_notify_key((uint64_t)(uintptr_t)pipe);
    if (wait) {
        queue = type == FD_TYPE_PIPE_R ? &pipe->read_waitq : &pipe->write_waitq;
        flags = pipe_lock_irqsave(pipe);
        while (*peer_opens == opens) {
            lock_scheduler();
            waitq_add(queue, current_task);
            if (task_has_pending_signals()) wake_task(current_task);
            unlock_scheduler();
            pipe_unlock_irqrestore(pipe, flags);
            schedule();
            if (task_has_pending_signals()) {
                pipe_release_reference(pipe, type);
                return -EINTR;
            }
            flags = pipe_lock_irqsave(pipe);
        }
        pipe_unlock_irqrestore(pipe, flags);
    }
    *result = pipe;
    return 0;
}

int pipe_has_hangup(pipe_t *pipe, uint64_t writer_opens) {
    return !pipe->writers &&
           (!pipe->named_node || ((named_pipe_t *)pipe)->writer_opens != writer_opens);
}

void pipe_release_reference(pipe_t *pipe, int type) {
    named_pipe_t **link;
    named_pipe_t *entry;
    vfs_node_t *node;
    uint64_t flags;
    uint64_t key;
    int last;

    if (!pipe) return;
    key = (uint64_t)(uintptr_t)pipe;
    node = pipe->named_node;
    if (node) spin_lock(&named_pipe_lock);
    flags = pipe_lock_irqsave(pipe);
    if (type != FD_TYPE_PIPE_W) pipe->readers--;
    if (type != FD_TYPE_PIPE_R) pipe->writers--;
    if (!pipe->writers) waitq_wake_all(&pipe->read_waitq);
    if (!pipe->readers) waitq_wake_all(&pipe->write_waitq);
    last = !pipe->readers && !pipe->writers;
    pipe_unlock_irqrestore(pipe, flags);
    if (node) {
        if (last) {
            entry = (named_pipe_t *)pipe;
            link = &named_pipe_head;
            while (*link != entry) link = &(*link)->next;
            *link = entry->next;
        }
        spin_unlock(&named_pipe_lock);
    }
    descriptor_ready_notify_key(key);
    if (last) {
        kfree(pipe->buffer);
        if (node) vfs_close(node);
        kfree(pipe);
    }
}

int vfs_check_perm_ids(vfs_node_t *node, int want, int real_ids) {
    uint64_t mode;
    uint64_t uid;
    uint64_t gid;
    int shift;
    int allowed;
    int i;

    if (!current_task) return -ESRCH;
    if (!node) return -ENOENT;

    uid = real_ids ? current_task->uid : current_task->euid;
    gid = real_ids ? current_task->gid : current_task->egid;

    if (uid == 0) return 0;

    mode = node->mask;

    if (uid == node->uid) {
        shift = 6;
    } else {
        shift = gid == node->gid ? 3 : 0;
        for (i = 0; current_task->groups && shift == 0 &&
             i < current_task->ngroups; i++) {
            if (current_task->groups[i] == node->gid) shift = 3;
        }
    }

    allowed = (int)((mode >> shift) & 7);
    if ((allowed & want) == want) return 0;
    return -EACCES;
}

int vfs_check_perm(vfs_node_t *node, int want) {
    return vfs_check_perm_ids(node, want, 0);
}

static int task_fd_alloc_from(int start) {
    int fd;

    if (!current_task || !current_task->fds) return -ESRCH;
    fd = task_fd_alloc(current_task, start < 0 ? 0 : start);
    if (fd < 0) return -EMFILE;
    current_task->fds[fd].type = FD_TYPE_FILE;
    return fd;
}

static char *resolve_cwd_path_alloc(const char *pathname) {
    char *path;
    char *input;

    input = copy_string_from_user_alloc(pathname);
    if (!input || input[0] == '/') return input;
    path = task_cwd_path(current_task, input);
    kfree(input);
    return path;
}

static int split_parent_child_inplace(char *path, char **parent,
                                      char **child) {
    char *slash;

    if (!path || !parent || !child) return -EINVAL;
    slash = strrchr(path, '/');
    if (!slash) {
        *parent = "/";
        *child = path;
    } else if (slash == path) {
        *parent = "/";
        *child = slash + 1;
    } else {
        *slash = '\0';
        *parent = path;
        *child = slash + 1;
    }
    return (*child)[0] ? 0 : -EINVAL;
}

int ramfs_err_to_errno(int r) {
    if (r >= 0) return r;
    switch (r) {
    case RAMFS_ERR_NOMEM: return -ENOMEM;
    case RAMFS_ERR_NOENT: return -ENOENT;
    case RAMFS_ERR_EXIST: return -EEXIST;
    case RAMFS_ERR_NOTDIR: return -ENOTDIR;
    case RAMFS_ERR_ISDIR: return -EISDIR;
    case RAMFS_ERR_NOTEMPTY: return -ENOTEMPTY;
    case RAMFS_ERR_NOSPC: return -ENOSPC;
    case RAMFS_ERR_INVAL: return -EINVAL;
    case RAMFS_ERR_NAMETOOLONG: return -ENAMETOOLONG;
    case RAMFS_ERR_PERM: return -EPERM;
    case RAMFS_ERR_BUSY: return -EBUSY;
    default: break;
    }
    return r < -11 ? r : -EIO;
}

int syscall_vfs_open_resolved(vfs_node_t *base, char *path, int flags, int mode) {
    uint64_t create_mode;
    char *parent_path;
    char *filename;
    int fd;
    int ret;
    vfs_node_t *node;
    vfs_node_t *parent;
    pipe_t *pipe;
    int pipe_type;
    int want;
    int perm_ret;
    uint64_t mount_flags;
    uint64_t offset;
    uint64_t writer_opens;
    int created;
    int follow_final;
    int locked;

    if (!path) return -EFAULT;
    if (!current_task) {
        kfree(path);
        return -ESRCH;
    }
    if (flags & VFS_O_PATH)
        flags &= VFS_O_PATH | VFS_O_NOFOLLOW | VFS_O_DIRECTORY | VFS_O_CLOEXEC;
    if ((flags & VFS_O_TMPFILE) == VFS_O_TMPFILE) {
        kfree(path);
        return -EOPNOTSUPP;
    }
    if ((flags & VFS_O_CREAT) && (flags & VFS_O_DIRECTORY)) {
        kfree(path);
        return -EINVAL;
    }
    if (!base && pty_path_supported(path) && !(flags & (VFS_O_DIRECTORY | VFS_O_PATH))) {
        fd = pty_open_path(path, flags);
        if (fd != PTY_OPEN_FALLBACK) {
            kfree(path);
            if (fd == PTY_OPEN_NOCTTY) return -ENXIO;
            return fd < 0 ? -ENODEV : fd;
        }
    }
    follow_final = !(flags & VFS_O_NOFOLLOW) &&
                   (flags & (VFS_O_CREAT | VFS_O_EXCL)) !=
                   (VFS_O_CREAT | VFS_O_EXCL);
    node = vfs_resolve_at(base, path, follow_final, 0, &ret);
    if (!node && ret != -ENOENT) {
        kfree(path);
        return ret;
    }
    created = 0;

    if (node && (flags & VFS_O_CREAT) && (flags & VFS_O_EXCL)) {
        vfs_unpin(node);
        kfree(path);
        return -EEXIST;
    }

    if (!node && (flags & VFS_O_CREAT)) {
        create_mode = (uint64_t)(mode & 0777);
        create_mode &= ~current_task->creation_mask;
        create_mode |= VFS_CREATE_EXCL;

        ret = split_parent_child_inplace(path, &parent_path, &filename);
        if (ret < 0) {
            kfree(path);
            return ret;
        }

        if (base && filename == path) parent_path = ".";
        parent = vfs_resolve_at(base, parent_path, 1, 0, &ret);
        if (!parent) {
            kfree(path);
            return ret;
        }
        if (vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY) {
            vfs_unpin(parent);
            kfree(path);
            return -EROFS;
        }
        perm_ret = vfs_check_perm(parent, VFS_PERM_WRITE | VFS_PERM_EXEC);
        if (perm_ret < 0) {
            vfs_unpin(parent);
            kfree(path);
            return perm_ret;
        }

        ret = vfs_create(parent, filename, create_mode);
        vfs_unpin(parent);
        if (parent_path == path) filename[-1] = '/';
        if (ret == 0) {
            node = vfs_resolve_at(base, path, follow_final, 0, &perm_ret);
            created = 1;
        } else if (!(flags & VFS_O_EXCL) && ramfs_err_to_errno(ret) == -EEXIST) {
            node = vfs_resolve_at(base, path, follow_final, 0, &perm_ret);
            if (!node) {
                kfree(path);
                return perm_ret;
            }
        } else {
            kfree(path);
            return ramfs_err_to_errno(ret);
        }
    }

    kfree(path);

    if (!node) {
        return -ENOENT;
    }

    if (!follow_final && !(flags & VFS_O_PATH) && VFS_GET_TYPE(node->flags) == VFS_SYMLINK) {
        vfs_unpin(node);
        return (flags & VFS_O_EXCL) && (flags & VFS_O_CREAT) ? -EEXIST : -ELOOP;
    }
    if ((flags & VFS_O_DIRECTORY) &&
        VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) {
        vfs_unpin(node);
        return -ENOTDIR;
    }
    if (VFS_GET_TYPE(node->flags) == VFS_DIRECTORY &&
        ((flags & 0x3) != VFS_O_RDONLY || (flags & VFS_O_TRUNC))) {
        vfs_unpin(node);
        return -EISDIR;
    }

    if (flags & VFS_O_PATH) {
        locked = task_fd_lock(current_task);
        fd = task_fd_reserve(current_task);
        if (fd >= 0) task_fd_install_file(current_task, fd, node, (uint64_t)flags, 0);
        task_fd_unlock(locked);
        if (fd < 0) {
            vfs_unpin(node);
            return -EMFILE;
        }
        return fd;
    }

    mount_flags = vfs_get_mount_flags_for_node(node);
    if (((flags & VFS_O_WRONLY) || (flags & VFS_O_RDWR) ||
         (flags & VFS_O_TRUNC)) &&
        (mount_flags & VFS_MS_RDONLY)) {
        vfs_unpin(node);
        return -EROFS;
    }
    if ((VFS_GET_TYPE(node->flags) == VFS_CHARDEVICE ||
         VFS_GET_TYPE(node->flags) == VFS_BLOCKDEVICE) &&
        (mount_flags & VFS_MS_NODEV)) {
        vfs_unpin(node);
        return -EACCES;
    }

    want = (flags & 0x3) == VFS_O_WRONLY ? 0 : VFS_PERM_READ;
    if ((flags & VFS_O_WRONLY) || (flags & VFS_O_RDWR))
        want |= VFS_PERM_WRITE;
    if (flags & VFS_O_TRUNC)
        want |= VFS_PERM_WRITE;
    perm_ret = created && node->uid == current_task->euid ? 0 :
               vfs_check_perm(node, want);
    if (perm_ret < 0) {
        vfs_unpin(node);
        return perm_ret;
    }

    locked = task_fd_lock(current_task);
    fd = task_fd_reserve(current_task);
    task_fd_unlock(locked);
    if (fd < 0) {
        vfs_unpin(node);
        return -EMFILE;
    }

    if (VFS_GET_TYPE(node->flags) == VFS_PIPE) {
        if ((flags & 0x3) == VFS_O_WRONLY) pipe_type = FD_TYPE_PIPE_W;
        else if ((flags & 0x3) == VFS_O_RDWR) pipe_type = FD_TYPE_PIPE_RW;
        else pipe_type = FD_TYPE_PIPE_R;
        ret = pipe_named_open(node, pipe_type, flags & VFS_O_NONBLOCK,
                              &pipe, &writer_opens);
        vfs_unpin(node);
        if (ret < 0) goto discard_fd;
        locked = task_fd_lock(current_task);
        current_task->fds[fd].type = pipe_type;
        current_task->fds[fd].node = node;
        current_task->fds[fd].private_data = pipe;
        current_task->fds[fd].flags = (uint64_t)flags;
        current_task->fds[fd].offset = writer_opens;
        __atomic_store_n(&current_task->fds[fd].in_use, 1, __ATOMIC_RELEASE);
        task_fd_unlock(locked);
        return fd;
    }

    if ((flags & VFS_O_TRUNC) && node->ops && node->ops->truncate) {
        ret = vfs_truncate(node, 0);
        if (ret != 0) {
            vfs_unpin(node);
            goto discard_fd;
        }
        flags &= ~VFS_O_TRUNC;
    }
    vfs_open(node, flags);
    vfs_unpin(node);
    offset = 0;
    if (evdev_is_node(node)) {
        ret = evdev_open_cursor(node, &offset);
        if (ret != 0) {
            vfs_close(node);
            goto discard_fd;
        }
    }

    locked = task_fd_lock(current_task);
    task_fd_install_file(current_task, fd, node, (uint64_t)flags, offset);
    inotify_notify(node, 0x00000020U, NULL);
    task_fd_unlock(locked);
    return fd;

discard_fd:
    locked = task_fd_lock(current_task);
    task_fd_free(current_task, fd);
    task_fd_unlock(locked);
    return ret < 0 ? ret : -EIO;
}

static int sys_vfs_open(uint64_t path_ptr, uint64_t flags_arg,
                        uint64_t mode_arg) {
    return syscall_openat(-100, (const char *)(uintptr_t)path_ptr,
                          (int)flags_arg, (int)mode_arg);
}

static int vfs_close_fd(int fd) {
    task_fd_t *tfd;
    pipe_t *p;
    vfs_node_t *node;
    int last;
    int endpoint;
    int pty_type;

    if (is_socket_fd(fd)) return socket_close_fd(fd);
    if (!current_task) return -ESRCH;
    if (fd < 0 || fd >= current_task->fds_capacity) return -EBADF;
    if (!current_task->fds[fd].in_use) return -EBADF;

    tfd = &current_task->fds[fd];
    if (event_descriptor_is_entry(tfd)) {
        event_descriptor_release(tfd);
        memset(tfd, 0, sizeof(*tfd));
        task_fd_reclaim_unused(current_task);
        return 0;
    }
    p = NULL;
    node = NULL;
    last = task_fd_position_release(tfd);
    if (FD_TYPE_IS_PIPE(tfd->type)) {
        p = (pipe_t *)tfd->private_data;
        pipe_release_reference(p, tfd->type);
        memset(tfd, 0, sizeof(*tfd));
        task_fd_reclaim_unused(current_task);
        return 0;
    }

    if (FD_TYPE_IS_PTY(tfd->type)) {
        endpoint = (int)(uintptr_t)tfd->private_data;
        pty_type = tfd->type;
        memset(tfd, 0, sizeof(*tfd));
        if (pty_type == FD_TYPE_PTY_MASTER)
            pty_close_master(endpoint);
        else
            pty_close_slave(endpoint);
        task_fd_reclaim_unused(current_task);
        return 0;
    }

    if (tfd->type == FD_TYPE_PATH) {
        node = tfd->node;
        memset(tfd, 0, sizeof(*tfd));
        vfs_unpin(node);
        task_fd_reclaim_unused(current_task);
        return 0;
    }

    if (tfd->type == FD_TYPE_FILE && tfd->node) {
        node = (vfs_node_t *)tfd->node;
        file_locks_release_process_node(getpid(), node);
        if (last) {
            file_flock_release(tfd->identity, node);
            inotify_notify(node, (tfd->flags & 3) == VFS_O_RDONLY ? 0x10U : 0x08U, NULL);
        }
        memset(tfd, 0, sizeof(*tfd));
        vfs_close(node);
        task_fd_reclaim_unused(current_task);
        return 0;
    }

    memset(tfd, 0, sizeof(*tfd));
    task_fd_reclaim_unused(current_task);
    return 0;
}

static int sys_vfs_close(int fd, const char *unused1, int unused2) {
    int locked;
    int ret;

    (void)unused1; (void)unused2;
    locked = task_fd_lock_foreign(current_task);
    ret = vfs_close_fd(fd);
    task_fd_unlock(locked);
    return ret;
}

static int sys_close_range(unsigned int first, const char *last_ptr,
                           unsigned int flags) {
    unsigned int last;
    int fd;
    int locked;

    if (!current_task) return -ESRCH;
    if (flags & ~6u) return -EINVAL;
    last = (unsigned int)(uintptr_t)last_ptr;
    if (first > last) return -EINVAL;
    if ((flags & 2u) && task_fd_unshare(current_task) < 0) return -ENOMEM;
    locked = task_fd_lock(current_task);
    socket_close_range(first, last, (flags & 4u) != 0);
    if (first >= (unsigned int)current_task->fds_capacity) {
        task_fd_unlock(locked);
        return 0;
    }
    if (last >= (unsigned int)current_task->fds_capacity)
        last = (unsigned int)current_task->fds_capacity - 1;
    if (flags & 4u) {
        for (fd = (int)first; fd <= (int)last; fd++) {
            if (current_task->fds[fd].in_use)
                current_task->fds[fd].flags |= VFS_O_CLOEXEC;
        }
        task_fd_unlock(locked);
        return 0;
    }
    task_fd_unlock(locked);
    for (fd = (int)last; fd >= (int)first; fd--) {
        if (fd < current_task->fds_capacity && current_task->fds[fd].in_use)
            sys_vfs_close(fd, NULL, 0);
    }
    return 0;
}

int sys_vfs_readdir(registers_t *regs) {
    int fd;
    uint64_t name_addr;
    uint64_t type_addr;
    uint64_t index;
    int i;
    task_fd_t *tfd;
    vfs_node_t *node;
    dirent_t local_copy;
    const char *entry_name;

    fd = (int)regs->rbx;
    name_addr = regs->rcx;
    type_addr = regs->rdx;
    index = regs->rsi;

    if (name_addr && !syscall_user_range_mapped(name_addr, 64, 1))
        return -EFAULT;
    if (type_addr &&
        !syscall_user_range_mapped(type_addr, sizeof(uint32_t), 1))
        return -EFAULT;

    if (!current_task) return -ESRCH;
    if (fd < 0 || fd >= current_task->fds_capacity) return -EBADF;
    if (!current_task->fds[fd].in_use) return -EBADF;

    tfd = &current_task->fds[fd];
    if (tfd->type != FD_TYPE_FILE || !tfd->node) return -EBADF;
    node = (vfs_node_t *)tfd->node;
    if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) return -ENOTDIR;

    if (vfs_readdir_copy(node, index, &local_copy) != 0) return -ENOENT;
    entry_name = vfs_dirent_name(&local_copy);

    if (name_addr) {
        i = 0;
        for (; i < 63 && entry_name[i]; i++) {
            ((char *)name_addr)[i] = entry_name[i];
        }
        ((char *)name_addr)[i] = '\0';
    }

    if (type_addr) *(uint32_t *)type_addr = (uint32_t)local_copy.type;
    vfs_dirent_release_name(&local_copy);
    return 0;
}

static int sys_vfs_readdir2(int fd, uint64_t name_addr, uint64_t capacity,
                            uint64_t type_addr, uint64_t index,
                            uint64_t required_addr) {
    task_fd_t *tfd;
    vfs_node_t *node;
    dirent_t local_copy;
    const char *entry_name;
    size_t required;
    uint32_t type;

    if (!current_task) return -ESRCH;
    if (fd < 0 || fd >= current_task->fds_capacity) return -EBADF;
    if (!current_task->fds[fd].in_use) return -EBADF;
    if (required_addr &&
        !syscall_user_range_mapped(required_addr, sizeof(size_t), 1)) return -EFAULT;
    if (type_addr &&
        !syscall_user_range_mapped(type_addr, sizeof(uint32_t), 1)) return -EFAULT;

    tfd = &current_task->fds[fd];
    if (tfd->type != FD_TYPE_FILE || !tfd->node) return -EBADF;
    node = (vfs_node_t *)tfd->node;
    if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) return -ENOTDIR;
    if (vfs_readdir_copy(node, index, &local_copy) != 0) return -ENOENT;

    entry_name = vfs_dirent_name(&local_copy);
    required = strlen(entry_name) + 1;
    if (required_addr) *(size_t *)(uintptr_t)required_addr = required;
    if (type_addr) {
        type = (uint32_t)local_copy.type;
        *(uint32_t *)(uintptr_t)type_addr = type;
    }
    if (!name_addr) {
        vfs_dirent_release_name(&local_copy);
        return capacity == 0 ? 0 : -EFAULT;
    }
    if (capacity < required) {
        vfs_dirent_release_name(&local_copy);
        return -ERANGE;
    }
    if (!syscall_user_range_mapped(name_addr, required, 1)) {
        vfs_dirent_release_name(&local_copy);
        return -EFAULT;
    }
    memcpy((void *)(uintptr_t)name_addr, entry_name, required);
    vfs_dirent_release_name(&local_copy);
    return 0;
}

static int sys_vfs_stat(int fd, const char *size_ptr, uint64_t type_ptr) {
    uint64_t size_addr;
    uint64_t type_addr;
    uint64_t size;
    uint64_t flags;
    task_fd_t *tfd;
    vfs_node_t *node;

    size_addr = (uint64_t)size_ptr;
    type_addr = (uint64_t)type_ptr;
    if (!current_task) return -ESRCH;
    if (fd < 0 || fd >= current_task->fds_capacity) return -EBADF;
    if (!current_task->fds[fd].in_use) return -EBADF;

    tfd = &current_task->fds[fd];
    if (tfd->type != FD_TYPE_FILE || !tfd->node) return -EBADF;
    node = (vfs_node_t *)tfd->node;
    size = node->length;
    flags = node->flags;
    
    if (size_addr && size_addr < KERNEL_VMA && size_addr >= 0x1000 &&
        copy_to_user((void *)size_addr, &size, sizeof(size)) < 0)
        return -EFAULT;
    if (type_addr && type_addr < KERNEL_VMA && type_addr >= 0x1000 &&
        copy_to_user((void *)type_addr, &flags, sizeof(flags)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_vfs_mounts(int unused1, const char *unused2, int unused3) {
    (void)unused1; (void)unused2; (void)unused3;
    vfs_list_mounts();
    return vfs_get_mount_count();
}

static int sys_vfs_create(uint64_t path_ptr, const char *perms_ptr, int unused) {
    uint64_t path_addr;
    char *path;
    char *parent_path;
    char *filename;
    uint64_t perms;
    int ret;
    vfs_node_t *parent;
    int perm_ret;
    int r;

    (void)unused;
    path_addr = (uint64_t)path_ptr;
    if (path_addr >= KERNEL_VMA || path_addr < 0x1000) return -EFAULT;
    path = resolve_cwd_path_alloc((const char *)path_addr);
    if (!path) return -EFAULT;
    perms = (uint64_t)(uintptr_t)perms_ptr;
    if (current_task) perms &= ~current_task->creation_mask;

    ret = split_parent_child_inplace(path, &parent_path, &filename);
    if (ret < 0) { kfree(path); return ret; }

    parent = vfs_namei(parent_path);
    if (!parent) { kfree(path); return -ENOENT; }
    if (vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY) {
        vfs_release(parent);
        kfree(path);
        return -EROFS;
    }
    perm_ret = vfs_check_perm(parent, VFS_PERM_WRITE | VFS_PERM_EXEC);
    if (perm_ret < 0) { vfs_release(parent); kfree(path); return perm_ret; }
    r = vfs_create(parent, filename, perms);
    vfs_release(parent);
    kfree(path);
    return r;
}

static int sys_vfs_mkdir(uint64_t path_ptr, const char *perms_ptr, int unused) {
    (void)unused;
    return syscall_mkdirat(-100, (const char *)(uintptr_t)path_ptr,
                           (int)(uintptr_t)perms_ptr);
}

static int sys_vfs_unlink(uint64_t path_ptr, const char *unused1, int unused2) {
    uint64_t path_addr;
    char *path;
    char *parent_path;
    char *filename;
    int ret;
    vfs_node_t *parent;
    int perm_ret;
    int r;

    (void)unused1; (void)unused2;
    path_addr = (uint64_t)path_ptr;
    if (path_addr >= KERNEL_VMA || path_addr < 0x1000) return -EFAULT;
    path = resolve_cwd_path_alloc((const char *)path_addr);
    if (!path) return -EFAULT;

    ret = split_parent_child_inplace(path, &parent_path, &filename);
    if (ret < 0) { kfree(path); return ret; }

    parent = vfs_namei(parent_path);
    if (!parent) { kfree(path); return -ENOENT; }
    if (vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY) {
        vfs_release(parent);
        kfree(path);
        return -EROFS;
    }
    perm_ret = vfs_dir_write_check(parent, filename);
    if (perm_ret < 0) { vfs_release(parent); kfree(path); return perm_ret; }
    r = vfs_unlink_checked(parent, filename, 0);
    vfs_release(parent);
    kfree(path);
    return r;
}

struct statfs_kernel {
    unsigned long f_type;
    unsigned long f_bsize;
    unsigned long long f_blocks;
    unsigned long long f_bfree;
    unsigned long long f_bavail;
    unsigned long long f_files;
    unsigned long long f_ffree;
    int f_fsid[2];
    unsigned long f_namelen;
    unsigned long f_frsize;
    unsigned long f_flags;
    unsigned long f_spare[4];
};

#define RAMFS_MAGIC     0x858458F6
#define PROCFS_MAGIC    0x9FA0
#define DEVFS_MAGIC     0x1373

static void fill_statfs(vfs_node_t *node, struct statfs_kernel *buf) {
    vfs_statfs_t st;
    const char *fsname;
    extern int ramfs_get_stats(ramfs_stats_t *stats);
    vfs_mount_t *best;
    vfs_mount_t *mount;
    int i;
    int mount_count;
    uint64_t total_kb;
    ramfs_stats_t rs;
    uint64_t used;
    squashfs_context_t *sqctx;

    memset(buf, 0, sizeof(struct statfs_kernel));
    buf->f_namelen = 255;

    best = vfs_get_mount_for_node(node);
    if (!best && node == vfs_get_root()) {
        mount_count = vfs_get_mount_count();
        for (i = 0; i < mount_count; i++) {
            mount = vfs_get_mount(i);
            if (mount && strcmp(mount->path, "/") == 0) {
                best = mount;
                break;
            }
        }
    }
    if (best) {
        buf->f_flags = best->flags;
        buf->f_fsid[0] = (uint32_t)best->device_id;
        buf->f_fsid[1] = (uint32_t)(best->device_id >> 32);
    }

    fsname = (best && best->fs_type && best->fs_type->name) ? best->fs_type->name : "";

    if (best && best->fs_type && best->fs_type->statfs) {
        memset(&st, 0, sizeof(st));
        if (best->fs_type->statfs(best->root, &st) == 0) {
            buf->f_type = st.type;
            buf->f_bsize = st.bsize;
            buf->f_frsize = st.bsize;
            buf->f_blocks = st.blocks;
            buf->f_bfree = st.bfree;
            buf->f_bavail = st.bfree > st.reserved ? st.bfree - st.reserved : 0;
            buf->f_files = st.files;
            buf->f_ffree = st.ffree;
            return;
        }
    }

    if (strcmp(fsname, "ramfs") == 0 || strcmp(fsname, "overlayfs") == 0) {
        if (ramfs_get_stats(&rs) == 0) {
            used = rs.used_size;
            sqctx = squashfs_get_context();
            if (sqctx && sqctx->base)
                used += sqctx->size;
            buf->f_type = RAMFS_MAGIC;
            buf->f_bsize = 4096;
            buf->f_frsize = 4096;
            buf->f_blocks = rs.total_size / 4096;
            buf->f_bfree = used < rs.total_size ? (rs.total_size - used) / 4096 : 0;
            buf->f_bavail = buf->f_bfree;
            buf->f_files = rs.file_count + rs.dir_count + 1000;
            buf->f_ffree = 1000;
            return;
        }
    }

    if (strcmp(fsname, "procfs") == 0) {
        total_kb = pfa_get_usable_ram_kb();
        buf->f_type = PROCFS_MAGIC;
        buf->f_bsize = 4096;
        buf->f_frsize = 4096;
        buf->f_blocks = (uint64_t)total_kb * 1024 / 4096;
        buf->f_bfree = buf->f_blocks;
        buf->f_bavail = buf->f_blocks;
        return;
    }

    if (strcmp(fsname, "devfs") == 0) {
        total_kb = pfa_get_usable_ram_kb();
        buf->f_type = DEVFS_MAGIC;
        buf->f_bsize = 4096;
        buf->f_frsize = 4096;
        buf->f_blocks = (uint64_t)total_kb * 1024 / 4096;
        buf->f_bfree = buf->f_blocks;
        buf->f_bavail = buf->f_blocks;
        return;
    }

    if (strcmp(fsname, "sysfs") == 0) {
        total_kb = pfa_get_usable_ram_kb();
        buf->f_type = 0x62656572;
        buf->f_bsize = 4096;
        buf->f_frsize = 4096;
        buf->f_blocks = (uint64_t)total_kb * 1024 / 4096;
        buf->f_bfree = buf->f_blocks;
        buf->f_bavail = buf->f_blocks;
        return;
    }

    buf->f_type = 0;
    buf->f_bsize = 4096;
    buf->f_frsize = 4096;
    buf->f_blocks = 0;
    buf->f_bfree = 0;
    buf->f_bavail = 0;
}

static int sys_statfs(uint64_t path_ptr, const char *size_ptr,
                      uint64_t buf_ptr_int) {
    uint64_t path_addr;
    int size;
    uint64_t buf_addr;
    uint64_t arg2_addr;
    char *path;
    vfs_node_t *node;
    struct statfs_kernel buf;
    int error;

    path_addr = (uint64_t)path_ptr;
    size = (int)(uintptr_t)size_ptr;
    buf_addr = (uint64_t)buf_ptr_int;
    arg2_addr = (uint64_t)(uintptr_t)size_ptr;
    if ((buf_addr < 0x1000 || buf_addr >= KERNEL_VMA) &&
        arg2_addr >= 0x1000 && arg2_addr < KERNEL_VMA) {
        buf_addr = arg2_addr;
        size = (int)sizeof(struct statfs_kernel);
    }
    if (path_addr >= KERNEL_VMA || path_addr < 0x1000) {
        return -EFAULT;
    }
    if (buf_addr >= KERNEL_VMA || buf_addr < 0x1000) {
        return -EFAULT;
    }

    if (size < (int)sizeof(struct statfs_kernel)) {
        return -EINVAL;
    }

    path = copy_string_from_user_alloc((const char *)path_addr);
    if (!path) return -EFAULT;
    if (!*path) {
        kfree(path);
        return -ENOENT;
    }
    node = vfs_namei_error(path, 1, &error);
    kfree(path);
    if (!node) return error;
    fill_statfs(node, &buf);
    vfs_release(node);
    return copy_to_user((void *)buf_addr, &buf, sizeof(buf)) < 0 ?
           -EFAULT : 0;
}

static int sys_fstatfs(int fd, const char *size_ptr, uint64_t buf_ptr_int) {
    int size;
    uint64_t buf_addr;
    uint64_t arg2_addr;
    struct statfs_kernel buf;
    task_fd_t *tfd;
    vfs_node_t *node;
    int locked;
    unsigned long type;

    size = (int)(uintptr_t)size_ptr;
    buf_addr = (uint64_t)buf_ptr_int;

    arg2_addr = (uint64_t)(uintptr_t)size_ptr;
    if ((buf_addr < 0x1000 || buf_addr >= KERNEL_VMA) &&
        arg2_addr >= 0x1000 && arg2_addr < KERNEL_VMA) {
        buf_addr = arg2_addr;
        size = (int)sizeof(struct statfs_kernel);
    }

    if (!current_task) return -ESRCH;
    if (buf_addr >= KERNEL_VMA || buf_addr < 0x1000) return -EFAULT;
    if (size < (int)sizeof(struct statfs_kernel)) return -EINVAL;

    locked = task_fd_lock(current_task);
    tfd = task_fd_get(current_task, fd);
    type = 0;
    if (tfd) {
        if (FD_TYPE_IS_PIPE(tfd->type)) type = 0x50495045;
        else if (tfd->type == FD_TYPE_SOCKET) type = 0x534f434b;
        else if (event_descriptor_is_entry(tfd)) type = 0x09041934;
        else if (tfd->type != FD_TYPE_FILE && tfd->type != FD_TYPE_PATH) type = DEVFS_MAGIC;
    }
    node = tfd && (tfd->type == FD_TYPE_FILE || tfd->type == FD_TYPE_PATH ||
                   FD_TYPE_IS_PIPE(tfd->type))
        ? tfd->node : NULL;
    if (node) vfs_pin(node);
    task_fd_unlock(locked);
    if (node) {
        fill_statfs(node, &buf);
        vfs_unpin(node);
    } else {
        if (!type) return -EBADF;
        memset(&buf, 0, sizeof(buf));
        buf.f_type = type;
        buf.f_bsize = PAGE_SIZE;
        buf.f_frsize = PAGE_SIZE;
        buf.f_namelen = 255;
    }
    return copy_to_user((void *)buf_addr, &buf, sizeof(buf)) < 0 ?
           -EFAULT : 0;
}

static int sys_vfs_mount_user(uint64_t source_ptr, const char *target_ptr,
                              uint64_t fstype_ptr, int flags_val,
                              uint64_t data_ptr) {
    char *source;
    char *target;
    char *fstype;
    char *data;
    vfs_node_t *mp_check;
    int ret;

    if (!current_task) return -ESRCH;
    if (!creds_has_capability(current_task, 21)) return -EPERM;
    target = copy_string_from_user_alloc(target_ptr);
    fstype = copy_string_from_user_alloc((const char *)(uintptr_t)fstype_ptr);
    source = source_ptr ?
             copy_string_from_user_alloc((const char *)(uintptr_t)source_ptr) :
             NULL;
    data = data_ptr ?
           copy_string_from_user_alloc((const char *)(uintptr_t)data_ptr) :
           NULL;
    ret = -EFAULT;
    if (!target || !fstype || (source_ptr && !source) ||
        (data_ptr && !data)) goto out;
    mp_check = vfs_namei(target);
    ret = -ENOENT;
    if (!mp_check) goto out;
    vfs_release(mp_check);
    ret = vfs_mount_flags(source, target, fstype, (uint64_t)flags_val, data);
out:
    kfree(source);
    kfree(target);
    kfree(fstype);
    kfree(data);
    return ret;
}

static int sys_vfs_umount2(uint64_t target_ptr, unsigned int flags, int unused) {
    char *target;
    int ret;

    (void)unused;
    if (!current_task) return -ESRCH;
    if (!creds_has_capability(current_task, 21)) return -EPERM;
    if (flags & ~15u) return -EINVAL;
    if ((flags & VFS_MNT_EXPIRE) && (flags & (VFS_MNT_FORCE | VFS_MNT_DETACH)))
        return -EINVAL;
    target = copy_string_from_user_alloc((const char *)(uintptr_t)target_ptr);
    if (!target) return -EFAULT;
    ret = vfs_unmount_path(target, flags);
    kfree(target);
    return ret;
}

static int sys_vfs_umount_user(uint64_t target_ptr, const char *unused1,
                               int unused2) {
    (void)unused1;
    (void)unused2;
    return sys_vfs_umount2(target_ptr, 0, 0);
}

static int sys_memfd_create(const char *name_ptr, const char *flags_ptr,
                            int unused) {
    char *name;
    vfs_node_t *node;
    int flags;
    int fd;
    int locked;

    (void)unused;
    if (!current_task) return -ESRCH;
    if (!name_ptr) return -EFAULT;
    flags = (int)(uintptr_t)flags_ptr;
    if (flags & ~(0x0001 | 0x0002 | 0x0004)) return -EINVAL;
    if (flags & 0x0004) return -EOPNOTSUPP;
    name = copy_string_from_user_alloc(name_ptr);
    if (!name) return -EFAULT;
    node = ramfs_create_memfd(name, flags & 0x0002);
    kfree(name);
    if (!node) return -ENOMEM;
    locked = task_fd_lock(current_task);
    fd = task_fd_alloc_from(0);
    if (fd < 0) {
        task_fd_unlock(locked);
        vfs_open(node, VFS_O_RDWR);
        vfs_close(node);
        return fd;
    }
    vfs_open(node, VFS_O_RDWR);
    current_task->fds[fd].type = FD_TYPE_FILE;
    current_task->fds[fd].node = node;
    current_task->fds[fd].offset = 0;
    current_task->fds[fd].flags = (uint64_t)VFS_O_RDWR |
        (flags & 0x0001 ? VFS_O_CLOEXEC : 0);
    task_fd_unlock(locked);
    return fd;
}

void syscalls_vfs_init(void) {
    syscall_table_set(SYSCALL_OPEN, (void *)(sys_vfs_open));
    syscall_table_set(SYSCALL_CLOSE, (void *)(sys_vfs_close));
    syscall_table_set(SYSCALL_VFS_OPEN, (void *)(sys_vfs_open));
    syscall_table_set(SYSCALL_VFS_CLOSE, (void *)(sys_vfs_close));
    syscall_table_set(SYSCALL_VFS_READ, (void *)(syscall_fd_read));
    syscall_table_set(SYSCALL_VFS_READDIR, (void *)((void*)1));
    syscall_table_set(SYSCALL_VFS_READDIR2, (void *)(sys_vfs_readdir2));
    syscall_table_set(SYSCALL_VFS_STAT, (void *)(sys_vfs_stat));
    syscall_table_set(SYSCALL_VFS_MOUNTS, (void *)(sys_vfs_mounts));
    syscall_table_set(SYSCALL_VFS_WRITE, (void *)(syscall_fd_write));
    syscall_table_set(SYSCALL_VFS_CREATE, (void *)(sys_vfs_create));
    syscall_table_set(SYSCALL_VFS_MKDIR, (void *)(sys_vfs_mkdir));
    syscall_table_set(SYSCALL_VFS_UNLINK, (void *)(sys_vfs_unlink));
    syscall_table_set(SYSCALL_STATFS, (void *)(sys_statfs));
    syscall_table_set(SYSCALL_FSTATFS, (void *)(sys_fstatfs));
    syscall_table_set(SYSCALL_VFS_MOUNT, (void *)(sys_vfs_mount_user));
    syscall_table_set(SYSCALL_VFS_UMOUNT, (void *)(sys_vfs_umount_user));
    syscall_table_set(SYSCALL_VFS_UMOUNT2, (void *)(sys_vfs_umount2));
    syscall_table_set(SYSCALL_CLOSE_RANGE, (void *)(sys_close_range));
    syscall_table_set(SYSCALL_MEMFD_CREATE, (void *)(sys_memfd_create));
}
