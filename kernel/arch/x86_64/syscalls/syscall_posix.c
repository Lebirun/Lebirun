#include "syscall_defs.h"
#include <lebirun/pit.h>
#include <lebirun/pty.h>
#include <lebirun/evdev.h>
#include <lebirun/common.h>
#include <lebirun/ramfs.h>
#include <lebirun/spinlock.h>
#include <lebirun/fs/ext4/ext4.h>
#include <lebirun/timekeeping.h>
#include <lebirun/hpet.h>
#include <lebirun/creds.h>
#include <lebirun/mem_map.h>
#include <lebirun/overlayfs.h>
#include <lebirun/squashfs.h>
#include <string.h>
#include <stdio.h>

extern int is_socket_fd(int fd);
extern int socket_fcntl(int fd, int cmd, int arg);
extern void socket_retain_task_fd(task_fd_t *descriptor);
extern void socket_release_task_fd(task_fd_t *descriptor);
extern int syscall_core_read_vectors(int fd, const void *iov, int count, int len);
void file_locks_release_process_node(pid_t owner, vfs_node_t *node);

#define fd_table (current_task->fds)
#define POSIX_AT_FDCWD -100

#define COPY_TRANSFER_SCRATCH_SIZE 16384

typedef struct {
    task_t *owner;
    vfs_node_t *mount_root;
    uint64_t physical;
    uint64_t pages;
    uint32_t active;
    int release_pending;
    squashfs_transfer_cache_t *cache;
} copy_transfer_session_t;

static copy_transfer_session_t copy_transfer_session;
static mutex_t copy_transfer_lock;

static void copy_transfer_release_locked(void) {
    if (copy_transfer_session.physical)
        pfa_free_contiguous(copy_transfer_session.physical,
                            copy_transfer_session.pages);
    memset(&copy_transfer_session, 0, sizeof(copy_transfer_session));
}

static copy_transfer_session_t *copy_transfer_acquire(task_t *owner,
                                                       vfs_node_t *output,
                                                       uint64_t data_size) {
    vfs_mount_t *mount;
    uint64_t total_size;
    uint64_t pages;
    uint64_t physical;
    uint8_t *memory;

    if (!owner || !output || data_size == 0) return NULL;
    mount = vfs_get_mount_for_node(output);
    if (!mount || !mount->root || !mount->fs_type ||
        !mount->fs_type->name || strcmp(mount->fs_type->name, "ext4") != 0)
        return NULL;
    mutex_lock(&copy_transfer_lock);
    if (copy_transfer_session.physical) {
        if (copy_transfer_session.owner == owner &&
            copy_transfer_session.mount_root == mount->root &&
            copy_transfer_session.cache &&
            copy_transfer_session.cache->data_capacity >= data_size &&
            !copy_transfer_session.release_pending) {
            copy_transfer_session.active++;
            mutex_unlock(&copy_transfer_lock);
            return &copy_transfer_session;
        }
        if (copy_transfer_session.owner != owner) {
            mutex_unlock(&copy_transfer_lock);
            return NULL;
        }
        copy_transfer_release_locked();
    }
    if (data_size > UINT64_MAX - COPY_TRANSFER_SCRATCH_SIZE) {
        mutex_unlock(&copy_transfer_lock);
        return NULL;
    }
    total_size = data_size + COPY_TRANSFER_SCRATCH_SIZE;
    pages = (total_size + PAGE_SIZE - 1) / PAGE_SIZE;
    physical = pfa_alloc_contiguous(pages);
    if (!physical) {
        mutex_unlock(&copy_transfer_lock);
        return NULL;
    }
    memory = (uint8_t *)(uintptr_t)(physical + KERNEL_VMA);
    memset(memory, 0, pages * PAGE_SIZE);
    copy_transfer_session.owner = owner;
    copy_transfer_session.mount_root = mount->root;
    copy_transfer_session.physical = physical;
    copy_transfer_session.pages = pages;
    copy_transfer_session.cache =
        (squashfs_transfer_cache_t *)(memory + data_size);
    copy_transfer_session.cache->data = memory;
    copy_transfer_session.cache->data_capacity = data_size;
    copy_transfer_session.cache->scratch = memory + data_size +
                                            sizeof(*copy_transfer_session.cache);
    copy_transfer_session.cache->scratch_capacity =
        pages * PAGE_SIZE - data_size - sizeof(*copy_transfer_session.cache);
    copy_transfer_session.active = 1;
    mutex_unlock(&copy_transfer_lock);
    return &copy_transfer_session;
}

static void copy_transfer_finish(copy_transfer_session_t *session) {
    mutex_lock(&copy_transfer_lock);
    if (session == &copy_transfer_session && copy_transfer_session.active) {
        copy_transfer_session.active--;
        if (copy_transfer_session.active == 0 &&
            copy_transfer_session.release_pending)
            copy_transfer_release_locked();
    }
    mutex_unlock(&copy_transfer_lock);
}

void copy_file_range_release_task(void *owner) {
    mutex_lock(&copy_transfer_lock);
    if (copy_transfer_session.owner == owner) {
        if (copy_transfer_session.active)
            copy_transfer_session.release_pending = 1;
        else
            copy_transfer_release_locked();
    }
    mutex_unlock(&copy_transfer_lock);
}

void copy_file_range_release_mount(vfs_node_t *root) {
    mutex_lock(&copy_transfer_lock);
    if (copy_transfer_session.mount_root == root) {
        if (copy_transfer_session.active)
            copy_transfer_session.release_pending = 1;
        else
            copy_transfer_release_locked();
    }
    mutex_unlock(&copy_transfer_lock);
}

#define posix_user_range_mapped(addr, size) \
    syscall_user_range_mapped((addr), (size), 0)

static int posix_user_read_u64(uint64_t addr, uint64_t *out) {
    if (!out) return -EFAULT;
    if (copy_from_user(out, (const void *)(uintptr_t)addr,
                       sizeof(uint64_t)) != 0)
        return -EFAULT;
    return 0;
}

static int posix_copy_user_string(char **out, const char *src_user,
                                  uint64_t max_len, uint64_t *length) {
    char *dst;
    char scratch[64];
    uint64_t addr;
    uint64_t cur;
    uint64_t chunk;
    uint64_t page_remaining;
    uint64_t i;
    uint64_t j;
    uint64_t alloc_len;
    uint64_t address_limit;

    if (!out || !src_user || max_len == 0) return -EFAULT;
    *out = NULL;
    addr = (uint64_t)src_user;
    if (addr < 0x1000 || addr >= KERNEL_VMA) return -EFAULT;
    address_limit = KERNEL_VMA - addr;
    if (max_len > address_limit) max_len = address_limit;
    i = 0;
    while (i < max_len) {
        cur = addr + i;
        chunk = max_len - i;
        page_remaining = PAGE_SIZE - (cur & (PAGE_SIZE - 1));
        if (chunk > page_remaining) chunk = page_remaining;
        if (chunk > sizeof(scratch)) chunk = sizeof(scratch);
        if (copy_from_user(scratch, (const void *)(uintptr_t)cur,
                           (size_t)chunk) != 0)
            return -EFAULT;
        for (j = 0; j < chunk; j++) {
            if (scratch[j] == '\0') {
                alloc_len = i + j + 1;
                dst = (char *)kmalloc(alloc_len);
                if (!dst) return -ENOMEM;
                if (i && copy_from_user(dst, src_user, (size_t)i) != 0) {
                    kfree(dst);
                    return -EFAULT;
                }
                memcpy(dst + i, scratch, j + 1);
                if (length) *length = alloc_len;
                *out = dst;
                return 0;
            }
        }
        i += chunk;
    }
    return -ENAMETOOLONG;
}

static int posix_read_shebang(vfs_node_t *node, uint64_t size,
                              uint8_t *header, uint64_t capacity,
                              char **interp_out, char **arg_out) {
    uint8_t *line;
    uint8_t *new_line;
    uint64_t next;
    uint64_t line_end;
    uint64_t i;
    uint64_t start;
    uint64_t interp_len;
    uint64_t arg_len;
    char *interp;
    char *arg;

    *interp_out = NULL;
    *arg_out = NULL;
    line = header;
    line_end = 2;
    for (;;) {
        while (line_end < capacity && line[line_end] != '\n' &&
               line[line_end] != '\r') line_end++;
        if (line_end < capacity || capacity == size) break;
        next = capacity > size / 2 ? size : capacity * 2;
        if (line == header) {
            new_line = kmalloc(next);
            if (new_line) memcpy(new_line, header, capacity);
        } else {
            new_line = krealloc(line, next);
        }
        if (!new_line) {
            if (line != header) kfree(line);
            return -ENOMEM;
        }
        line = new_line;
        if (vfs_read(node, capacity, next - capacity, line + capacity) != next - capacity) {
            kfree(line);
            return -EIO;
        }
        capacity = next;
    }

    i = 2;
    while (i < line_end && (line[i] == ' ' || line[i] == '\t')) i++;
    start = i;
    while (i < line_end && line[i] != ' ' && line[i] != '\t') i++;
    interp_len = i - start;
    if (interp_len == 0) {
        if (line != header) kfree(line);
        return -ENOEXEC;
    }
    interp = (char *)kmalloc((size_t)interp_len + 1);
    if (!interp) {
        if (line != header) kfree(line);
        return -ENOMEM;
    }
    memcpy(interp, line + start, (size_t)interp_len);
    interp[interp_len] = '\0';

    while (i < line_end && (line[i] == ' ' || line[i] == '\t')) i++;
    start = i;
    while (line_end > start &&
           (line[line_end - 1] == ' ' || line[line_end - 1] == '\t')) {
        line_end--;
    }
    arg_len = line_end - start;
    arg = NULL;
    if (arg_len) {
        arg = (char *)kmalloc((size_t)arg_len + 1);
        if (!arg) {
            kfree(interp);
            if (line != header) kfree(line);
            return -ENOMEM;
        }
        memcpy(arg, line + start, (size_t)arg_len);
        arg[arg_len] = '\0';
    }
    if (line != header) kfree(line);
    *interp_out = interp;
    *arg_out = arg;
    return 0;
}

static void posix_free_string_array(char **arr, int count) {
    int i;

    if (!arr) return;
    for (i = 0; i < count; i++) {
        if (arr[i]) kfree(arr[i]);
    }
    kfree(arr);
}

static int posix_copy_user_string_array(char ***out, int *out_count,
                                        uint64_t array_addr,
                                        uint64_t *remaining) {
    char **arr;
    char **new_arr;
    uint64_t str_addr;
    uint64_t slot_addr;
    int count;
    int cap;
    int new_cap;
    int ret;
    uint64_t string_len;
    uint64_t used;

    if (!out || !out_count || !remaining) return -EFAULT;
    *out = NULL;
    *out_count = 0;
    if (!array_addr) return 0;
    cap = 0;
    arr = NULL;
    count = 0;
    while (count < INT32_MAX) {
        slot_addr = array_addr + (uint64_t)count * sizeof(uint64_t);
        if (slot_addr < array_addr) {
            posix_free_string_array(arr, count);
            return -EFAULT;
        }
        ret = posix_user_read_u64(slot_addr, &str_addr);
        if (ret != 0) {
            posix_free_string_array(arr, count);
            return ret;
        }
        if (!str_addr) break;
        if (*remaining <= sizeof(uint64_t)) {
            posix_free_string_array(arr, count);
            return -E2BIG;
        }
        if (count + 1 >= cap) {
            if (cap > INT32_MAX / 2) {
                posix_free_string_array(arr, count);
                return -E2BIG;
            }
            new_cap = cap ? cap * 2 : 8;
            new_arr = (char **)krealloc(arr, new_cap * sizeof(char *));
            if (!new_arr) {
                posix_free_string_array(arr, count);
                return -ENOMEM;
            }
            arr = new_arr;
            cap = new_cap;
        }
        ret = posix_copy_user_string(&arr[count], (const char *)str_addr,
                                     *remaining - sizeof(uint64_t), &string_len);
        if (ret != 0) {
            posix_free_string_array(arr, count);
            return ret;
        }
        used = (string_len + 7u) & ~7u;
        if (used > *remaining - sizeof(uint64_t)) {
            kfree(arr[count]);
            posix_free_string_array(arr, count);
            return -E2BIG;
        }
        *remaining -= used + sizeof(uint64_t);
        count++;
    }
    if (count == INT32_MAX) {
        posix_free_string_array(arr, count);
        return -E2BIG;
    }
    if (arr) arr[count] = NULL;
    *out = arr;
    *out_count = count;
    return 0;
}

static int kernel_ptr_mapped(uint64_t addr) {
    if (addr < KERNEL_VMA) return 0;
    return vmm_get_phys_in_pml4(vmm_get_kernel_cr3(), addr) != 0;
}

static int vfs_node_ptr_sane(vfs_node_t *node) {
    uint64_t a;
    if (!node) return 0;
    a = (uint64_t)node;
    if ((a & 0xFFFFFF00) == 0xFEFEFE00) return 0;
    if (a < KERNEL_VMA || a >= 0xFFFFFFFFFFFFFF00ULL) return 0;
    if (!kernel_ptr_mapped(a)) return 0;
    if (!kernel_ptr_mapped(a + (uint64_t)sizeof(vfs_node_t) - 1)) return 0;
    return 1;
}

static void fd_release_entry(task_fd_t *tfd) {
    int pipe_type;
    vfs_node_t *node_to_close;
    pipe_t *pipe_to_release;
    int last;
    int pty_endpoint;
    int pty_type;

    if (!tfd || !tfd->in_use) return;
    if (event_descriptor_is_entry(tfd)) {
        event_descriptor_release(tfd);
        memset(tfd, 0, sizeof(*tfd));
        return;
    }

    if (tfd->type == FD_TYPE_SOCKET) {
        socket_release_task_fd(tfd);
        return;
    }

    node_to_close = NULL;
    pipe_to_release = NULL;
    pipe_type = 0;
    last = task_fd_position_release(tfd);
    pty_endpoint = -1;
    pty_type = 0;

    if (FD_TYPE_IS_PIPE(tfd->type)) {
        pipe_to_release = (pipe_t *)tfd->private_data;
        pipe_type = tfd->type;
    } else if (FD_TYPE_IS_PTY(tfd->type)) {
        pty_endpoint = (int)(uintptr_t)tfd->private_data;
        pty_type = tfd->type;
    } else if (tfd->type == FD_TYPE_PATH) {
        vfs_unpin(tfd->node);
    } else if (tfd->type == FD_TYPE_FILE && tfd->node) {
        node_to_close = (vfs_node_t *)tfd->node;
        if (current_task)
            file_locks_release_process_node(getpid(), node_to_close);
        if (last) file_flock_release(tfd->identity, node_to_close);
    }

    memset(tfd, 0, sizeof(*tfd));

    pipe_release_reference(pipe_to_release, pipe_type);

    if (node_to_close) {
        vfs_close(node_to_close);
    }
    if (pty_endpoint >= 0) {
        if (pty_type == FD_TYPE_PTY_MASTER)
            pty_close_master(pty_endpoint);
        else
            pty_close_slave(pty_endpoint);
    }
}

static void fd_retain_entry(task_fd_t *tfd, int cross_table) {
    pipe_t *p;
    vfs_node_t *node;

    if (!tfd || !tfd->in_use) return;
    if (event_descriptor_is_entry(tfd)) {
        event_descriptor_retain(tfd, cross_table);
        return;
    }
    if (tfd->type == FD_TYPE_SOCKET) {
        socket_retain_task_fd(tfd);
        return;
    }
    if (FD_TYPE_IS_PTY(tfd->type)) {
        pty_retain_endpoint((int)(uintptr_t)tfd->private_data);
        return;
    }
    if (tfd->type == FD_TYPE_PATH) {
        vfs_pin(tfd->node);
        return;
    }
    if (tfd->type == FD_TYPE_FILE && tfd->node) {
        node = (vfs_node_t *)tfd->node;
        vfs_open(node, 0);
        return;
    }
    if (tfd->private_data && FD_TYPE_IS_PIPE(tfd->type)) {
        p = (pipe_t *)tfd->private_data;
        pipe_retain_reference(p, tfd->type);
    }
}

static int fd_alloc_from(int start) {
    if (!current_task) return -1;
    return task_fd_alloc(current_task, start < 0 ? 0 : start);
}

static int fd_alloc(void) {
    return fd_alloc_from(0);
}

static int fd_copy_entry(int oldfd, int newfd, int flags, int replace) {
    task_fd_t copy;
    int result;

    copy = fd_table[oldfd];
    copy.ref_count = 1;
    result = task_fd_position_share(&fd_table[oldfd], &copy);
    if (result < 0) return result;
    copy.flags = (copy.flags & ~(uint64_t)VFS_O_CLOEXEC) |
                 (flags & VFS_O_CLOEXEC);
    fd_retain_entry(&copy, 0);
    if (replace && fd_table[newfd].in_use) fd_release_entry(&fd_table[newfd]);
    fd_table[newfd] = copy;
    return newfd;
}

static int fd_dup_from(int oldfd, int minfd, int flags) {
    int newfd;
    int result;

    if (!task_fd_get(current_task, oldfd)) return -EBADF;
    newfd = fd_alloc_from(minfd);
    if (newfd < 0) return -EMFILE;
    result = fd_copy_entry(oldfd, newfd, flags, 0);
    if (result < 0) task_fd_free(current_task, newfd);
    return result;
}

static int fd_dup2(int oldfd, int newfd, int flags) {
    if (!task_fd_get(current_task, oldfd) || newfd < 0) return -EBADF;
    if (oldfd == newfd) return newfd;
    if ((unsigned long)newfd >= task_rlimit_get(current_task, 7, 0))
        return -EBADF;
    if (newfd >= current_task->fds_capacity &&
        task_fd_ensure_capacity(current_task, newfd) != 0) return -EMFILE;
    if (!fd_table[newfd].in_use && fd_table[newfd].identity) return -EBUSY;
    return fd_copy_entry(oldfd, newfd, flags, 1);
}

static int sys_dup(int oldfd, const char *unused1, int unused2) {
    int locked;
    int ret;

    (void)unused1; (void)unused2;
    locked = task_fd_lock(current_task);
    ret = fd_dup_from(oldfd, 0, 0);
    task_fd_unlock(locked);
    return ret;
}

static int sys_dup2(int oldfd, const char *newfd_ptr, int unused) {
    int locked;
    int ret;

    (void)unused;
    locked = task_fd_lock_foreign(current_task);
    ret = fd_dup2(oldfd, (int)(uintptr_t)newfd_ptr, 0);
    task_fd_unlock(locked);
    return ret;
}

static int sys_pipe2(int *pipefd, int flags);

static int sys_pipe(uint64_t pipefd_ptr, const char *unused1, int unused2) {
    (void)unused1;
    (void)unused2;
    return sys_pipe2((int *)(uintptr_t)pipefd_ptr, 0);
}

static int64_t sys_getcwd(uint64_t buf_ptr, const char *size_ptr, int native) {
    uint64_t buf_addr;
    uint64_t size;
    char *cwd;
    int result;
    uint64_t len;
    buf_addr = (uint64_t)buf_ptr;
    size = (uint64_t)(uintptr_t)size_ptr;
    if (!buf_addr || buf_addr >= KERNEL_VMA || buf_addr < 0x1000) return -EFAULT;
    if (size == 0) return -EINVAL;
    cwd = task_cwd_path(current_task, NULL);
    if (!cwd) return -ENOMEM;
    len = strlen(cwd) + 1;
    result = 0;
    if (len > size) result = -ERANGE;
    else if (copy_to_user((void *)buf_addr, cwd, len) != 0) result = -EFAULT;
    kfree(cwd);
    return result ? result : (int64_t)(native ? buf_ptr : len);
}

static int sys_chdir(uint64_t path_ptr, const char *unused1, int unused2) {
    uint64_t addr;
    char *path;
    char *resolved;
    vfs_node_t *node;
    int ret;

    (void)unused1; (void)unused2;
    addr = (uint64_t)path_ptr;
    ret = posix_copy_user_string(&path, (const char *)addr, UINT64_MAX, NULL);
    if (ret < 0) return ret;
    if (strncmp(path, "/ro", 3) == 0 && (path[3] == '\0' || path[3] == '/')) {
        kfree(path);
        return -EACCES;
    }
    node = vfs_namei(path);
    if (!node) { kfree(path); return -ENOENT; }
    if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) { vfs_release(node); kfree(path); return -ENOTDIR; }
    if (!current_task) { vfs_release(node); kfree(path); return -EFAULT; }
    ret = vfs_check_perm(node, VFS_PERM_EXEC);
    if (ret < 0) { vfs_release(node); kfree(path); return ret; }
    resolved = vfs_get_path_alloc(node);
    ret = task_set_cwd(current_task, resolved ? resolved : path);
    if (resolved) kfree(resolved);
    vfs_release(node);
    kfree(path);
    return ret == 0 ? 0 : -ENOMEM;
}

static int sys_chroot(const char *path_arg, int unused1, int unused2) {
    char *path;
    char *canonical;
    vfs_node_t *node;
    int result;

    (void)unused1;
    (void)unused2;
    if (!current_task) return -ESRCH;
    if (!creds_has_capability(current_task, 18)) return -EPERM;
    result = posix_copy_user_string(&path, path_arg, UINT64_MAX, NULL);
    if (result < 0) return result;
    node = vfs_namei(path);
    kfree(path);
    if (!node) return -ENOENT;
    if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) {
        vfs_release(node);
        return -ENOTDIR;
    }
    canonical = vfs_get_path_alloc(node);
    if (!canonical) {
        vfs_release(node);
        return -EINVAL;
    }
    result = task_set_root(current_task, canonical);
    if (result == 0) result = task_set_cwd(current_task, "/");
    kfree(canonical);
    vfs_release(node);
    return result == 0 ? 0 : -ENOMEM;
}

static int sys_pivot_root(const char *new_root_arg, const char *put_old_arg,
                          int unused) {
    char *new_root;
    char *put_old;
    char *new_canonical;
    char *old_canonical;
    vfs_node_t *new_node;
    vfs_node_t *old_node;
    vfs_mount_t *new_mount;
    size_t new_length;
    int result;

    (void)unused;
    if (!current_task) return -ESRCH;
    if (!creds_has_capability(current_task, 21)) return -EPERM;
    result = posix_copy_user_string(&new_root, new_root_arg, UINT64_MAX, NULL);
    if (result < 0) return result;
    result = posix_copy_user_string(&put_old, put_old_arg, UINT64_MAX, NULL);
    if (result < 0) {
        kfree(new_root);
        return result;
    }
    new_node = vfs_namei(new_root);
    old_node = vfs_namei(put_old);
    kfree(new_root);
    kfree(put_old);
    if (!new_node || !old_node) {
        if (new_node) vfs_release(new_node);
        if (old_node) vfs_release(old_node);
        return -ENOENT;
    }
    if (VFS_GET_TYPE(new_node->flags) != VFS_DIRECTORY ||
        VFS_GET_TYPE(old_node->flags) != VFS_DIRECTORY) {
        vfs_release(new_node);
        vfs_release(old_node);
        return -ENOTDIR;
    }
    new_mount = vfs_get_mount_for_node(new_node);
    if (!new_mount || new_mount->root != new_node || new_node == old_node) {
        vfs_release(new_node);
        vfs_release(old_node);
        return -EINVAL;
    }
    new_canonical = vfs_get_path_alloc(new_node);
    old_canonical = vfs_get_path_alloc(old_node);
    if (!new_canonical || !old_canonical) {
        if (new_canonical) kfree(new_canonical);
        if (old_canonical) kfree(old_canonical);
        vfs_release(new_node);
        vfs_release(old_node);
        return -EINVAL;
    }
    new_length = strlen(new_canonical);
    if (strncmp(old_canonical, new_canonical, new_length) != 0 ||
        old_canonical[new_length] != '/') {
        kfree(new_canonical);
        kfree(old_canonical);
        vfs_release(new_node);
        vfs_release(old_node);
        return -EINVAL;
    }
    result = task_set_root(current_task, new_canonical);
    if (result == 0) result = task_set_cwd(current_task, "/");
    kfree(new_canonical);
    kfree(old_canonical);
    vfs_release(new_node);
    vfs_release(old_node);
    return result == 0 ? 0 : -ENOMEM;
}

static int sys_access(uint64_t path_ptr, const char *mode_ptr, int unused) {
    (void)unused;
    return syscall_faccessat(POSIX_AT_FDCWD, (const char *)(uintptr_t)path_ptr,
                             (int)(uintptr_t)mode_ptr);
}

static inline uint64_t vfs_mask_to_unix_perms(uint64_t mask) {
    if (mask != 0 && (mask & ~0x07u) == 0) {
        uint64_t perms = 0;
        if (mask & VFS_PERM_READ) perms |= 0444;
        if (mask & VFS_PERM_WRITE) perms |= 0222;
        if (mask & VFS_PERM_EXEC) perms |= 0111;
        return perms;
    }
    return mask & 07777u;
}

static inline uint64_t vfs_node_to_unix_mode(const vfs_node_t *node) {
    uint64_t perms;

    perms = 0;
    if (node && node->mask) {
        perms = vfs_mask_to_unix_perms(node->mask);
    }

    if (!node) {
        return S_IFREG | 0644;
    }

    switch (VFS_GET_TYPE(node->flags)) {
        case VFS_DIRECTORY:
            return S_IFDIR | perms;
        case VFS_SYMLINK:
            return S_IFLNK | perms;
        case VFS_CHARDEVICE:
            return S_IFCHR | perms;
        case VFS_BLOCKDEVICE:
            return S_IFBLK | perms;
        case VFS_PIPE:
            return S_IFIFO | perms;
        case VFS_SOCKET:
            return S_IFSOCK | perms;
        default:
            return S_IFREG | perms;
    }
}

static int sys_stat(uint64_t path_ptr, const char *buf_ptr, int unused) {
    (void)unused;
    return syscall_fstatat(POSIX_AT_FDCWD,
                           (const char *)(uintptr_t)path_ptr,
                           (uint64_t)(uintptr_t)buf_ptr, 0);
}
void vfs_stat_usage(vfs_node_t *node, struct kernel_stat *st) {
    vfs_mount_t *mount;
    uint64_t device;
    uint64_t links;
    uint64_t blocks;

    links = ramfs_node_link_count(node);
    mount = vfs_get_mount_for_node(node);
    device = mount ? mount->device_id : 1;
    st->st_dev = (device & 0xff) | ((device & ~0xffULL) << 12);
    blocks = node->length / 512 + (node->length % 512 != 0);
    if (node->ops && node->ops->stat_usage)
        node->ops->stat_usage(node, &links, &blocks);
    st->st_nlink = links;
    st->st_blocks = blocks;
}

static int fd_stat_locked(int fd, struct kernel_stat *st) {
    int pty_fd;
    vfs_node_t *node;
    uint64_t node_address;

    if (fd < 0 || fd >= current_task->fds_capacity || !fd_table[fd].in_use) return -EBADF;
    memset(st, 0, sizeof(struct kernel_stat));
    
    if (fd_table[fd].type == FD_TYPE_STDIN ||
        fd_table[fd].type == FD_TYPE_STDOUT ||
        fd_table[fd].type == FD_TYPE_STDERR) {
        st->st_mode = S_IFCHR | 0620;
        st->st_rdev = 0x8801;
        st->st_blksize = 1024;
        st->st_nlink = 1;
        goto done;
    }
    
    if (fd >= 0 && fd < current_task->fds_capacity && fd_table[fd].in_use) {
        if (FD_TYPE_IS_PIPE(fd_table[fd].type)) {
            node = (vfs_node_t *)fd_table[fd].node;
            if (node && VFS_GET_TYPE(node->flags) == VFS_PIPE) {
                vfs_stat_usage(node, st);
                st->st_ino = node->inode ? node->inode : 1;
                st->st_mode = vfs_node_to_unix_mode(node);
                st->st_uid = node->uid;
                st->st_gid = node->gid;
                st->st_atim.tv_sec = node->atime;
                st->st_atim.tv_nsec = node->atime_nsec;
                st->st_mtim.tv_sec = node->mtime;
                st->st_mtim.tv_nsec = node->mtime_nsec;
                st->st_ctim.tv_sec = node->ctime;
                st->st_ctim.tv_nsec = node->ctime_nsec;
            } else {
                st->st_mode = S_IFIFO | 0600;
            }
            st->st_blksize = 4096;
            st->st_nlink = 1;
            goto done;
        }
        
        if (FD_TYPE_IS_PTY(fd_table[fd].type)) {
            pty_fd = (int)(uintptr_t)fd_table[fd].private_data;
            if (pty_fd < 0) return -EBADF;
            st->st_mode = S_IFCHR | 0620;
            st->st_rdev = 0x8801;
            st->st_blksize = 1024;
            st->st_nlink = 1;
            goto done;
        }

        if (event_descriptor_is_entry(&fd_table[fd])) {
            st->st_mode = 0600;
            st->st_nlink = 1;
            st->st_blksize = PAGE_SIZE;
            goto done;
        }

        if (fd_table[fd].type == FD_TYPE_SOCKET) {
            st->st_mode = S_IFSOCK | 0600;
            st->st_blksize = 4096;
            st->st_nlink = 1;
            goto done;
        }
        
        node = (vfs_node_t *)fd_table[fd].node;
        if (node) {
            node_address = (uint64_t)node;
            if ((node_address & 0xFFFF0000u) == 0xFEFE0000u) {
                node = NULL;
            }
        }
        if (node) {
            st->st_ino = node->inode ? node->inode : 1;

            st->st_mode = vfs_node_to_unix_mode(node);
            st->st_uid = node->uid;
            st->st_gid = node->gid;
            vfs_stat_usage(node, st);
            st->st_size = node->length;
            st->st_blksize = 4096;
            st->st_atim.tv_sec = node->atime;
            st->st_atim.tv_nsec = node->atime_nsec;
            st->st_mtim.tv_sec = node->mtime;
            st->st_mtim.tv_nsec = node->mtime_nsec;
            st->st_ctim.tv_sec = node->ctime;
            st->st_ctim.tv_nsec = node->ctime_nsec;
            goto done;
        }
    }
    
    return -EBADF;
done:
    return 0;
}

int vfs_fd_stat(int fd, struct kernel_stat *st) {
    int locked;
    int result;

    if (!current_task) return -ESRCH;
    locked = task_fd_lock(current_task);
    result = fd_stat_locked(fd, st);
    task_fd_unlock(locked);
    return result;
}

static int sys_fstat(int fd, const char *buf_ptr, int unused) {
    struct kernel_stat st;
    int result;

    (void)unused;
    result = vfs_fd_stat(fd, &st);
    if (result < 0) return result;
    return copy_to_user((void *)buf_ptr, &st, sizeof(st)) < 0 ? -EFAULT : 0;
}

static int64_t sys_lseek_new(int fd, const char *offset_ptr, int whence) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    int64_t offset;
    int64_t base;
    int64_t new_offset;
    vfs_node_t *node;
    task_fd_t *tfd;
    uint64_t position;
    int result;
    if (!current_task) return -ESRCH;
    if (fd < 0 || fd >= current_task->fds_capacity) return -EBADF;
    if (!current_task->fds[fd].in_use) return -EBADF;

    tfd = &current_task->fds[fd];
    if (FD_TYPE_IS_PTY(tfd->type) || tfd->type == FD_TYPE_SOCKET) return -ESPIPE;
    if (FD_TYPE_IS_PIPE(tfd->type)) return -ESPIPE;
    if (tfd->type == FD_TYPE_STDIN || tfd->type == FD_TYPE_STDOUT || tfd->type == FD_TYPE_STDERR) return -ESPIPE;
    if (tfd->type != FD_TYPE_FILE || !tfd->node) return -EBADF;

    node = (vfs_node_t *)tfd->node;
    if (evdev_is_node(node)) return -ESPIPE;
    task_fd_io_begin(&io, tfd, NULL);

    offset = (int64_t)(intptr_t)offset_ptr;
    switch (whence) {
        case VFS_SEEK_DATA:
        case VFS_SEEK_HOLE:
            if (offset < 0 || VFS_GET_TYPE(node->flags) != VFS_FILE)
                return -EINVAL;
            position = (uint64_t)offset;
            result = vfs_seek_sparse(node, &position, whence);
            if (result < 0) return result;
            if (position > INT64_MAX) return -EOVERFLOW;
            task_fd_position_set(tfd, position);
            return (int64_t)position;
        case VFS_SEEK_SET:
            base = 0;
            break;
        case VFS_SEEK_CUR:
            if (task_fd_position_get(tfd) > INT64_MAX) return -EOVERFLOW;
            base = (int64_t)task_fd_position_get(tfd);
            break;
        case VFS_SEEK_END:
            if (node->length > INT64_MAX) return -EOVERFLOW;
            base = (int64_t)node->length;
            break;
        default:
            return -EINVAL;
    }

    if (offset < -base) return -EINVAL;
    if (offset > INT64_MAX - base) return -EOVERFLOW;
    new_offset = base + offset;
    task_fd_position_set(tfd, (uint64_t)new_offset);
    return new_offset;
}

extern volatile uint64_t tick_count;
#define pit_ticks tick_count

static int syscall_cpu_clock(int clock_id, uint64_t *nanoseconds) {
    task_usage_t usage;
    uint64_t frequency;
    uint64_t ticks;
    pid_t pid;
    int thread;
    int mode;

    pid = 0;
    mode = 2;
    if (clock_id == 2 || clock_id == 3) {
        thread = clock_id == 3;
    } else if (clock_id < 0) {
        pid = ~(clock_id >> 3);
        thread = (clock_id & 4) != 0;
        mode = clock_id & 3;
        if (mode == 3) return -EINVAL;
    } else {
        return -EINVAL;
    }
    if (task_get_usage(pid, thread, 0, &usage) < 0) return -EINVAL;
    frequency = pit_freq ? pit_freq : 1000;
    ticks = usage.utime + (mode == 1 ? 0 : usage.stime);
    if (ticks / frequency > UINT64_MAX / 1000000000ULL) return -EOVERFLOW;
    *nanoseconds = ticks / frequency * 1000000000ULL +
        ticks % frequency * 1000000000ULL / frequency;
    return 0;
}

static int sys_clock_gettime(int clock_id, const char *tp_ptr, int unused) {
    uint64_t tp_addr;
    struct kernel_timespec *ts;
    uint64_t nanoseconds;
    struct kernel_timespec value;
    int result;
    
    (void)unused;
    tp_addr = (uint64_t)(uintptr_t)tp_ptr;
    if (!tp_addr || tp_addr >= KERNEL_VMA || tp_addr < 0x1000)
        return -EFAULT;
    if (timekeeping_get_ns(clock_id, &nanoseconds) != 0) {
        result = syscall_cpu_clock(clock_id, &nanoseconds);
        if (result < 0) return result;
    }
    ts = (struct kernel_timespec *)tp_addr;
    value.tv_sec = (long)(nanoseconds / 1000000000ULL);
    value.tv_nsec = (long)(nanoseconds % 1000000000ULL);
    if (copy_to_user(ts, &value, sizeof(value)) != 0) return -EFAULT;
    return 0;
}

static int sys_gettimeofday(uint64_t tv_ptr, const char *tz_ptr, int unused) {
    uint64_t tv_addr;
    struct kernel_timeval *tv;
    uint64_t nanoseconds;
    struct kernel_timeval value;
    
    (void)tz_ptr; (void)unused;
    tv_addr = (uint64_t)tv_ptr;
    if (!tv_addr) return 0;
    if (tv_addr >= KERNEL_VMA || tv_addr < 0x1000)
        return -EFAULT;
    tv = (struct kernel_timeval *)tv_addr;
    nanoseconds = timekeeping_realtime_ns();
    value.tv_sec = (long)(nanoseconds / 1000000000ULL);
    value.tv_usec = (long)((nanoseconds % 1000000000ULL) / 1000);
    if (copy_to_user(tv, &value, sizeof(value)) != 0) return -EFAULT;
    return 0;
}

static int timespec_to_ns(const struct kernel_timespec *value,
                          uint64_t *nanoseconds) {
    uint64_t seconds;

    if (!value || !nanoseconds) return -EFAULT;
    if (value->tv_sec < 0 || value->tv_nsec < 0 ||
        value->tv_nsec >= 1000000000L) return -EINVAL;
    seconds = (uint64_t)value->tv_sec;
    if (seconds > (UINT64_MAX - (uint64_t)value->tv_nsec) /
        1000000000ULL) return -EOVERFLOW;
    *nanoseconds = seconds * 1000000000ULL +
                   (uint64_t)value->tv_nsec;
    return 0;
}

static int sys_clock_settime(int clock_id, const char *tp_ptr, int unused) {
    struct kernel_timespec value;
    uint64_t nanoseconds;
    int result;

    (void)unused;
    if (clock_id != TIMEKEEPING_CLOCK_REALTIME) return -EINVAL;
    if (!current_task || !creds_has_capability(current_task, 25))
        return -EPERM;
    if (!tp_ptr) return -EFAULT;
    if (copy_from_user(&value, tp_ptr, sizeof(value)) != 0)
        return -EFAULT;
    result = timespec_to_ns(&value, &nanoseconds);
    if (result != 0) return result;
    if (timekeeping_set_realtime_ns(nanoseconds) != 0) return -EINVAL;
    task_futex_realtime_changed();
    task_timers_realtime_changed();
    return 0;
}

static int sys_settimeofday(uint64_t tv_ptr, const char *tz_ptr, int unused) {
    struct kernel_timeval value;
    uint64_t seconds;
    uint64_t nanoseconds;

    (void)unused;
    if (!current_task || !creds_has_capability(current_task, 25))
        return -EPERM;
    if (tz_ptr) return -EINVAL;
    if (!tv_ptr) return -EFAULT;
    if (copy_from_user(&value, (const void *)(uintptr_t)tv_ptr,
                       sizeof(value)) != 0) return -EFAULT;
    if (value.tv_sec < 0 || value.tv_usec < 0 || value.tv_usec >= 1000000L)
        return -EINVAL;
    seconds = (uint64_t)value.tv_sec;
    if (seconds > (UINT64_MAX - (uint64_t)value.tv_usec * 1000ULL) /
        1000000000ULL) return -EOVERFLOW;
    nanoseconds = seconds * 1000000000ULL +
                  (uint64_t)value.tv_usec * 1000ULL;
    if (timekeeping_set_realtime_ns(nanoseconds) != 0) return -EINVAL;
    task_futex_realtime_changed();
    task_timers_realtime_changed();
    return 0;
}

static int sys_clock_getres(int clock_id, const char *tp_ptr, int unused) {
    struct kernel_timespec value;
    uint64_t resolution;

    (void)unused;
    if (timekeeping_get_ns(clock_id, &resolution) == 0) {
        resolution = tsc_available() ? 1 : hpet_available() ? hpet_resolution_ns() : 1000;
    } else {
        if (syscall_cpu_clock(clock_id, &resolution) < 0) return -EINVAL;
        resolution = 1000000000ULL / (pit_freq ? pit_freq : 1000);
    }
    if (!tp_ptr) return 0;
    value.tv_sec = (long)(resolution / 1000000000ULL);
    value.tv_nsec = (long)(resolution % 1000000000ULL);
    if (copy_to_user((void *)tp_ptr, &value, sizeof(value)) != 0)
        return -EFAULT;
    return 0;
}

static int sys_clock_nanosleep(int clock_id, const char *flags_ptr,
                               uint64_t request_ptr,
                               uint64_t remain_ptr) {
    struct kernel_timespec request;
    struct kernel_timespec remain;
    uint64_t requested_ns;
    uint64_t now_ns;
    uint64_t sleep_ns;
    uint64_t deadline_ns;
    uint64_t start_ns;
    uint64_t elapsed_ns;
    uint64_t generation;
    uint64_t frequency;
    uint64_t ticks;
    uint64_t fraction;
    int flags;
    int result;

    flags = (int)(uintptr_t)flags_ptr;
    if (flags & ~1) return -EINVAL;
    if (timekeeping_get_ns(clock_id, &now_ns) != 0) return -EINVAL;
    if (!request_ptr) return -EFAULT;
    if (copy_from_user(&request, (const void *)(uintptr_t)request_ptr,
                       sizeof(request)) != 0) return -EFAULT;
    result = timespec_to_ns(&request, &requested_ns);
    if (result != 0) return result;
    if (timekeeping_get_ns(clock_id, &now_ns) != 0) return -EINVAL;
    if ((flags & 1) && clock_id == TIMEKEEPING_CLOCK_REALTIME) {
        frequency = pit_freq ? pit_freq : 1000;
        for (;;) {
            generation = descriptor_ready_generation();
            if (timekeeping_get_ns(clock_id, &now_ns) != 0) return -EINVAL;
            if (requested_ns <= now_ns) return 0;
            if (task_has_pending_signals()) return -EINTR;
            sleep_ns = requested_ns - now_ns;
            fraction = (sleep_ns % 1000000000ULL * frequency + 999999999ULL) /
                       1000000000ULL;
            if (__builtin_mul_overflow(sleep_ns / 1000000000ULL, frequency, &ticks) ||
                ticks >= UINT64_MAX - fraction)
                ticks = UINT64_MAX - 1;
            else
                ticks += fraction;
            descriptor_ready_wait_borrowed_keys(generation, ticks, NULL, 0);
        }
    }
    start_ns = now_ns;
    sleep_ns = requested_ns;
    if (flags & 1) {
        if (requested_ns <= now_ns) return 0;
        deadline_ns = requested_ns;
    } else {
        if (sleep_ns > UINT64_MAX - start_ns) return -EOVERFLOW;
        deadline_ns = start_ns + sleep_ns;
    }
    result = task_sleep_until(deadline_ns);
    if (result != -EINTR) return result;
    if (!(flags & 1) && remain_ptr) {
        now_ns = timekeeping_monotonic_ns();
        elapsed_ns = now_ns >= start_ns ? now_ns - start_ns : 0;
        sleep_ns = elapsed_ns < sleep_ns ? sleep_ns - elapsed_ns : 0;
        remain.tv_sec = (long)(sleep_ns / 1000000000ULL);
        remain.tv_nsec = (long)(sleep_ns % 1000000000ULL);
        if (copy_to_user((void *)(uintptr_t)remain_ptr, &remain,
                         sizeof(remain)) != 0) return -EFAULT;
    }
    return -EINTR;
}

static int execve_at(int dirfd, const char *path_ptr, const char *argv_ptr,
                      uint64_t envp_ptr, unsigned int flags) {
    char **argv;
    char **envp;
    char **new_argv;
    char *path;
    char *script_path;
    size_t script_size;
    uint64_t argv_addr;
    uint64_t envp_addr;
    uint64_t size;
    uint64_t read_len;
    uint64_t header_size;
    uint64_t interp_size;
    int argc;
    int envc;
    int result;
    int ret;
    int new_argc;
    int prefix;
    uint64_t exec_budget;
    uint64_t stack_limit;
    char *shebang_interp;
    char *shebang_arg;
    int shebang_has_arg;
    int relative_fd;
    int close_on_exec;
    int locked;
    task_fd_t *entry;
    vfs_node_t *base;
    registers_t *regs;
    vfs_node_t *node;
    vfs_node_t *interp_node;
    uint8_t header[256];

    argv = NULL;
    envp = NULL;
    new_argv = NULL;
    path = NULL;
    node = NULL;
    interp_node = NULL;
    shebang_interp = NULL;
    shebang_arg = NULL;
    argc = 0;
    envc = 0;

    if (!current_task) return -ESRCH;
    if (flags & ~0x1100u) return -EINVAL;
    argv_addr = (uint64_t)argv_ptr;
    envp_addr = (uint64_t)envp_ptr;

    stack_limit = task_rlimit_get(current_task, 3, 0);
    exec_budget = USER_STACK_TOP - USER_STACK_FLOOR;
    if (stack_limit < exec_budget) exec_budget = stack_limit;
    ret = posix_copy_user_string(&path, path_ptr, exec_budget, NULL);
    if (ret != 0) return ret;
    if (!*path && !(flags & 0x1000u)) {
        kfree(path);
        return -ENOENT;
    }
    relative_fd = *path != '/' && dirfd != POSIX_AT_FDCWD;
    close_on_exec = 0;
    base = NULL;
    if (relative_fd) {
        locked = task_fd_lock(current_task);
        entry = task_fd_get(current_task, dirfd);
        if (!entry || !entry->node) {
            task_fd_unlock(locked);
            kfree(path);
            return -EBADF;
        }
        base = entry->node;
        close_on_exec = (entry->flags & VFS_O_CLOEXEC) != 0;
        vfs_pin(base);
        task_fd_unlock(locked);
    }
    if (!*path && base) {
        node = base;
        base = NULL;
    } else {
        node = vfs_resolve_at(base, *path ? path : ".", !(flags & 0x100u), 0, &ret);
    }
    vfs_unpin(base);
    if (!node) {
        kfree(path);
        return ret;
    }
    if (vfs_get_mount_flags_for_node(node) & VFS_MS_NOEXEC ||
        VFS_GET_TYPE(node->flags) == VFS_SYMLINK) {
        ret = VFS_GET_TYPE(node->flags) == VFS_SYMLINK ? -ELOOP : -EACCES;
        vfs_unpin(node);
        kfree(path);
        return ret;
    }
    vfs_open(node, 0);
    vfs_unpin(node);
    if (VFS_GET_TYPE(node->flags) == VFS_DIRECTORY ||
        ((node->mask & ~7ULL) && vfs_check_perm(node, VFS_PERM_EXEC) < 0)) {
        vfs_close(node);
        kfree(path);
        return -EACCES;
    }
    ret = posix_copy_user_string_array(&argv, &argc, argv_addr,
                                       &exec_budget);
    if (ret != 0) {
        vfs_close(node);
        kfree(path);
        return ret;
    }

    ret = posix_copy_user_string_array(&envp, &envc, envp_addr,
                                       &exec_budget);
    if (ret != 0) {
        posix_free_string_array(argv, argc);
        vfs_close(node);
        kfree(path);
        return ret;
    }

    size = node->length;
    if (size == 0) {
        vfs_close(node);
        posix_free_string_array(envp, envc);
        posix_free_string_array(argv, argc);
        kfree(path);
        return -ENOEXEC;
    }

    header_size = size;
    if (header_size > sizeof(header)) {
        header_size = sizeof(header);
    }
    read_len = vfs_read(node, 0, header_size, header);
    if (read_len != header_size) {
        vfs_close(node);
        posix_free_string_array(envp, envc);
        posix_free_string_array(argv, argc);
        kfree(path);
        return -EIO;
    }

    if (header_size >= 2 && header[0] == '#' && header[1] == '!') {
        if (relative_fd) {
            script_path = NULL;
            ret = -ENOENT;
            if (!close_on_exec) {
                script_size = strlen(path) + sizeof("/proc/self/fd/") + 12;
                script_path = kmalloc(script_size);
                ret = -ENOMEM;
                if (script_path) {
                    snprintf(script_path, script_size, "/proc/self/fd/%d%s%s",
                             dirfd, *path ? "/" : "", path);
                    ret = 0;
                }
            }
            if (ret < 0) {
                vfs_close(node);
                posix_free_string_array(envp, envc);
                posix_free_string_array(argv, argc);
                kfree(path);
                return ret;
            }
            kfree(path);
            path = script_path;
        }
        ret = posix_read_shebang(node, size, header, header_size,
                                 &shebang_interp, &shebang_arg);
        if (ret != 0) {
            vfs_close(node);
            posix_free_string_array(envp, envc);
            posix_free_string_array(argv, argc);
            kfree(path);
            return ret;
        }
        shebang_has_arg = shebang_arg != NULL;

        vfs_close(node);
        node = NULL;

        interp_node = vfs_namei(shebang_interp);
        if (!interp_node) {
            if (shebang_arg) kfree(shebang_arg);
            kfree(shebang_interp);
            posix_free_string_array(envp, envc);
            posix_free_string_array(argv, argc);
            kfree(path);
            return -ENOENT;
        }
        if (vfs_get_mount_flags_for_node(interp_node) & VFS_MS_NOEXEC) {
            vfs_release(interp_node);
            if (shebang_arg) kfree(shebang_arg);
            kfree(shebang_interp);
            posix_free_string_array(envp, envc);
            posix_free_string_array(argv, argc);
            kfree(path);
            return -EACCES;
        }
        vfs_open(interp_node, 0);
        interp_size = interp_node->length;
        if (interp_size == 0) {
            vfs_close(interp_node);
            if (shebang_arg) kfree(shebang_arg);
            kfree(shebang_interp);
            posix_free_string_array(envp, envc);
            posix_free_string_array(argv, argc);
            kfree(path);
            return -ENOEXEC;
        }

        prefix = 2 + shebang_has_arg;
        new_argc = prefix + (argc > 1 ? argc - 1 : 0);
        new_argv = krealloc(argv, (size_t)(new_argc + 1) * sizeof(*argv));
        if (!new_argv) {
            vfs_close(interp_node);
            if (shebang_arg) kfree(shebang_arg);
            kfree(shebang_interp);
            posix_free_string_array(envp, envc);
            posix_free_string_array(argv, argc);
            kfree(path);
            return -ENOMEM;
        }
        argv = new_argv;
        if (argc) kfree(argv[0]);
        if (argc > 1)
            memmove(argv + prefix, argv + 1, (size_t)(argc - 1) * sizeof(*argv));
        argv[0] = shebang_interp;
        if (shebang_has_arg) argv[1] = shebang_arg;
        argv[prefix - 1] = path;
        argc = new_argc;
        argv[argc] = NULL;
        node = interp_node;
    } else if (!argc) {
        argv = kmalloc(2 * sizeof(*argv));
        if (!argv) {
            vfs_close(node);
            posix_free_string_array(envp, envc);
            kfree(path);
            return -ENOMEM;
        }
        argv[0] = path;
        argv[1] = NULL;
        argc = 1;
    } else {
        kfree(path);
    }

    regs = current_task->syscall_frame;
    if (!regs) {
        vfs_close(node);
        posix_free_string_array(envp, envc);
        posix_free_string_array(argv, argc);
        return -EFAULT;
    }

    result = task_exec_node_with_owned_args(node, regs, argc, argv,
                                            envc, envp);
    vfs_close(node);

    if (result == 0) {
        syscall_set_exec_completed();
        if (current_task) {
            current_task->exec_completed = 1;
        }
        __asm__ volatile ("" ::: "memory");
    }

    return result;
}

static int sys_execve(uint64_t path_ptr, const char *argv_ptr, uint64_t envp_ptr) {
    return execve_at(POSIX_AT_FDCWD, (const char *)(uintptr_t)path_ptr,
                     argv_ptr, envp_ptr, 0);
}

static int sys_execveat(int dirfd, const char *path, const char *argv,
                        uint64_t envp, unsigned int flags) {
    return execve_at(dirfd, path, argv, envp, flags);
}

#define F_DUPFD  0
#define F_GETFD  1
#define F_SETFD  2
#define F_GETFL  3
#define F_SETFL  4
#define F_GETLK  5
#define F_SETLK  6
#define F_SETLKW 7
#define F_DUPFD_CLOEXEC 1030
#define F_ADD_SEALS 1033
#define F_GET_SEALS 1034

#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2

#define FILE_LOCK_POSIX 0
#define FILE_LOCK_FLOCK 1

typedef struct kernel_flock {
    int16_t l_type;
    int16_t l_whence;
    int64_t l_start;
    int64_t l_len;
    pid_t l_pid;
} kernel_flock_t;

typedef struct file_lock_record {
    vfs_node_t *node;
    uint64_t owner;
    uint64_t start;
    uint64_t end;
    int type;
    int kind;
    struct file_lock_record *next;
} file_lock_record_t;

static file_lock_record_t *file_locks;
static spinlock_t file_locks_lock = {0};

static int file_lock_overlaps(file_lock_record_t *lock, uint64_t start,
                              uint64_t end) {
    return lock->start < end && start < lock->end;
}

static file_lock_record_t *file_lock_conflict(vfs_node_t *node, uint64_t owner,
                                               uint64_t start, uint64_t end,
                                               int type, int kind) {
    file_lock_record_t *lock;

    lock = file_locks;
    while (lock) {
        if (lock->node == node && lock->owner != owner && lock->kind == kind &&
            file_lock_overlaps(lock, start, end) &&
            (type == F_WRLCK || lock->type == F_WRLCK))
            return lock;
        lock = lock->next;
    }
    return NULL;
}

static file_lock_record_t *file_lock_detach_owned(vfs_node_t *node,
                                                   uint64_t owner,
                                                   uint64_t start,
                                                   uint64_t end, int kind) {
    file_lock_record_t **link;
    file_lock_record_t *lock;
    file_lock_record_t *removed;

    removed = NULL;
    link = &file_locks;
    while (*link) {
        lock = *link;
        if (lock->node == node && lock->owner == owner &&
            (kind < 0 || lock->kind == kind) &&
            file_lock_overlaps(lock, start, end)) {
            *link = lock->next;
            lock->next = removed;
            removed = lock;
        } else {
            link = &lock->next;
        }
    }
    return removed;
}

static void file_lock_free_records(file_lock_record_t *records) {
    file_lock_record_t *next;

    while (records) {
        next = records->next;
        kfree(records);
        records = next;
    }
}

void file_locks_release_process_node(pid_t owner, vfs_node_t *node) {
    file_lock_record_t *removed;

    if (!node) return;
    spin_lock(&file_locks_lock);
    removed = file_lock_detach_owned(node, owner, 0, UINT64_MAX, FILE_LOCK_POSIX);
    spin_unlock(&file_locks_lock);
    file_lock_free_records(removed);
}

void file_flock_release(uint64_t identity, vfs_node_t *node) {
    file_lock_record_t *removed;

    spin_lock(&file_locks_lock);
    removed = file_lock_detach_owned(node, identity, 0, UINT64_MAX, FILE_LOCK_FLOCK);
    spin_unlock(&file_locks_lock);
    file_lock_free_records(removed);
}

void file_locks_release_process(pid_t owner) {
    file_lock_record_t **link;
    file_lock_record_t *lock;
    file_lock_record_t *removed;

    removed = NULL;
    spin_lock(&file_locks_lock);
    link = &file_locks;
    while (*link) {
        lock = *link;
        if (lock->kind == FILE_LOCK_POSIX && lock->owner == (uint64_t)owner) {
            *link = lock->next;
            lock->next = removed;
            removed = lock;
        } else {
            link = &lock->next;
        }
    }
    spin_unlock(&file_locks_lock);
    file_lock_free_records(removed);
}

static int file_lock_set(vfs_node_t *node, uint64_t owner, uint64_t start,
                         uint64_t end, int type, int kind, int wait) {
    file_lock_record_t *record;
    file_lock_record_t *removed;
    file_lock_record_t *conflict;
    file_lock_record_t **link;
    file_lock_record_t *lock;
    file_lock_record_t *right;

    record = NULL;
    right = NULL;
    if (type != F_UNLCK) {
        record = (file_lock_record_t *)kmalloc(sizeof(file_lock_record_t));
        if (!record) return -ENOMEM;
        record->node = node;
        record->owner = owner;
        record->start = start;
        record->end = end;
        record->type = type;
        record->kind = kind;
        record->next = NULL;
    }

    for (;;) {
        removed = NULL;
        spin_lock(&file_locks_lock);
        conflict = type == F_UNLCK ? NULL :
            file_lock_conflict(node, owner, start, end, type, kind);
        if (!conflict) {
            for (lock = file_locks; lock; lock = lock->next) {
                if (lock->node == node && lock->owner == owner &&
                    lock->kind == kind && lock->start < start && lock->end > end)
                    break;
            }
            if (lock && !right) {
                spin_unlock(&file_locks_lock);
                right = kmalloc(sizeof(*right));
                if (!right) {
                    kfree(record);
                    return -ENOMEM;
                }
                continue;
            }
            link = &file_locks;
            while ((lock = *link) != NULL) {
                if (lock->node != node || lock->owner != owner ||
                    lock->kind != kind || !file_lock_overlaps(lock, start, end)) {
                    link = &lock->next;
                } else if (lock->start < start) {
                    if (lock->end > end) {
                        *right = *lock;
                        right->start = end;
                        lock->next = right;
                        right = NULL;
                    }
                    lock->end = start;
                    link = &lock->next;
                } else if (lock->end > end) {
                    lock->start = end;
                    link = &lock->next;
                } else {
                    *link = lock->next;
                    lock->next = removed;
                    removed = lock;
                }
            }
            if (record) {
                record->next = file_locks;
                file_locks = record;
                record = NULL;
            }
        }
        spin_unlock(&file_locks_lock);
        file_lock_free_records(removed);
        if (!conflict) {
            kfree(right);
            return 0;
        }
        if (!wait) {
            kfree(record);
            kfree(right);
            return -EAGAIN;
        }
        if (signal_pending_mask(current_task)) {
            kfree(record);
            kfree(right);
            return -EINTR;
        }
        sleep_ticks(1);
    }
}

static int file_lock_range(vfs_node_t *node, task_fd_t *tfd,
                           kernel_flock_t *flock, uint64_t *start,
                           uint64_t *end) {
    int64_t base;
    int64_t first;
    int64_t last;

    if (flock->l_whence == VFS_SEEK_SET) base = 0;
    else if (flock->l_whence == VFS_SEEK_CUR)
        base = (int64_t)task_fd_position_get(tfd);
    else if (flock->l_whence == VFS_SEEK_END)
        base = (int64_t)node->length;
    else return -EINVAL;
    if (__builtin_add_overflow(base, flock->l_start, &first) || first < 0)
        return -EINVAL;
    if (flock->l_len == 0) {
        *start = (uint64_t)first;
        *end = UINT64_MAX;
        return 0;
    }
    if (flock->l_len > 0) {
        if (__builtin_add_overflow(first, flock->l_len, &last) || last <= first)
            return -EINVAL;
        *start = (uint64_t)first;
        *end = (uint64_t)last;
        return 0;
    }
    if (__builtin_add_overflow(first, flock->l_len, &last) || last < 0)
        return -EINVAL;
    *start = (uint64_t)last;
    *end = (uint64_t)first;
    return *start < *end ? 0 : -EINVAL;
}

static int sys_fcntl(int fd, const char *cmd_ptr, uint64_t arg_value) {
    int arg;
    int cmd;
    int access;
    int minfd;
    uint32_t seals;
    int newfd;
    uint64_t user_addr;
    uint64_t start;
    uint64_t end;
    kernel_flock_t flock;
    file_lock_record_t *conflict;
    vfs_node_t *node;
    int result;
    int locked;
    task_fd_t *entry;

    arg = (int)arg_value;
    cmd = (int)(uintptr_t)cmd_ptr;
    if (!current_task) return -ESRCH;
    if (is_socket_fd(fd)) return socket_fcntl(fd, cmd, arg);
    if (fd < 0 || fd >= current_task->fds_capacity || !fd_table[fd].in_use) return -EBADF;
    if (fd_table[fd].type == FD_TYPE_PATH && cmd != F_GETFD && cmd != F_SETFD &&
        cmd != F_DUPFD && cmd != F_DUPFD_CLOEXEC && cmd != F_GETFL) return -EBADF;
    if (cmd == F_GETFL || cmd == F_SETFL) {
        locked = task_fd_lock(current_task);
        if (event_descriptor_is_entry(task_fd_get(current_task, fd))) {
            result = event_descriptor_status(&fd_table[fd], cmd == F_SETFL ? &arg : NULL);
            task_fd_unlock(locked);
            return cmd == F_SETFL ? 0 : result;
        }
        task_fd_unlock(locked);
    }
    switch (cmd) {
        case F_DUPFD:
        case F_DUPFD_CLOEXEC:
            minfd = arg;
            if (minfd < 0 || (unsigned long)minfd >= task_rlimit_get(current_task, 7, 0))
                return -EINVAL;
            locked = task_fd_lock(current_task);
            newfd = fd_dup_from(fd, minfd, cmd == F_DUPFD_CLOEXEC ? VFS_O_CLOEXEC : 0);
            task_fd_unlock(locked);
            return newfd;
        case F_GETFD:
        case F_SETFD:
            locked = task_fd_lock(current_task);
            entry = task_fd_get(current_task, fd);
            result = -EBADF;
            if (entry) {
                if (cmd == F_GETFD) {
                    result = (entry->flags & VFS_O_CLOEXEC) != 0;
                } else {
                    entry->flags = (entry->flags & ~(uint64_t)VFS_O_CLOEXEC) |
                                   ((arg & 1) ? VFS_O_CLOEXEC : 0);
                    result = 0;
                }
            }
            task_fd_unlock(locked);
            return result;
        case F_GETFL:
            return (int)(task_fd_status_flags(&fd_table[fd]) & ~(uint64_t)(VFS_O_CLOEXEC |
                VFS_O_CREAT | VFS_O_EXCL | VFS_O_NOCTTY | VFS_O_TRUNC));
        case F_SETFL:
            locked = task_fd_lock(current_task);
            result = -EBADF;
            if (task_fd_get(current_task, fd)) {
                task_fd_set_status_flags(&fd_table[fd], (uint64_t)arg);
                result = 0;
            }
            task_fd_unlock(locked);
            return result;
        case F_GETLK:
        case F_SETLK:
        case F_SETLKW:
            if (fd_table[fd].type != FD_TYPE_FILE || !fd_table[fd].node)
                return -EBADF;
            user_addr = arg_value;
            if (copy_from_user(&flock, (const void *)(uintptr_t)user_addr,
                               sizeof(flock)) != 0)
                return -EFAULT;
            if (flock.l_type != F_RDLCK && flock.l_type != F_WRLCK &&
                flock.l_type != F_UNLCK)
                return -EINVAL;
            node = (vfs_node_t *)fd_table[fd].node;
            result = file_lock_range(node, &fd_table[fd], &flock,
                                     &start, &end);
            if (result != 0) return result;
            if (cmd == F_GETLK) {
                spin_lock(&file_locks_lock);
                conflict = file_lock_conflict(node, getpid(), start,
                                              end, flock.l_type,
                                              FILE_LOCK_POSIX);
                if (conflict) {
                    flock.l_type = (int16_t)conflict->type;
                    flock.l_whence = VFS_SEEK_SET;
                    flock.l_start = (int64_t)conflict->start;
                    flock.l_len = conflict->end == UINT64_MAX ? 0 :
                        (int64_t)(conflict->end - conflict->start);
                    flock.l_pid = conflict->owner;
                } else {
                    flock.l_type = F_UNLCK;
                }
                spin_unlock(&file_locks_lock);
                if (copy_to_user((void *)(uintptr_t)user_addr, &flock,
                                 sizeof(flock)) != 0)
                    return -EFAULT;
                return 0;
            }
            access = task_fd_status_flags(&fd_table[fd]) & 3;
            if ((flock.l_type == F_RDLCK && access == VFS_O_WRONLY) ||
                (flock.l_type == F_WRLCK && access == VFS_O_RDONLY))
                return -EBADF;
            return file_lock_set(node, getpid(), start, end,
                                 flock.l_type, FILE_LOCK_POSIX,
                                 cmd == F_SETLKW);
        case F_ADD_SEALS: {
            if (fd_table[fd].type != FD_TYPE_FILE || !fd_table[fd].node)
                return -EBADF;
            return ramfs_node_add_seals(
                (vfs_node_t *)fd_table[fd].node, (uint32_t)arg);
        }
        case F_GET_SEALS:
            if (fd_table[fd].type != FD_TYPE_FILE || !fd_table[fd].node)
                return -EBADF;
            result = ramfs_node_get_seals(
                (vfs_node_t *)fd_table[fd].node, &seals);
            if (result != 0) return result;
            return (int)seals;
        default:
            return -EINVAL;
    }
}

static int sys_truncate(uint64_t path_ptr, const char *len_ptr, int unused) {
    uint64_t length;
    char *path;
    vfs_node_t *node;
    int result;

    (void)unused;
    length = (uint64_t)(uintptr_t)len_ptr;
    if (length > INT64_MAX) return -EINVAL;
    result = posix_copy_user_string(&path,
                                    (const char *)(uintptr_t)path_ptr,
                                    UINT64_MAX, NULL);
    if (result < 0) return result;
    node = vfs_namei(path);
    kfree(path);
    if (!node) return -ENOENT;
    if (VFS_GET_TYPE(node->flags) == VFS_DIRECTORY) {
        vfs_release(node);
        return -EISDIR;
    }
    if (vfs_get_mount_flags_for_node(node) & VFS_MS_RDONLY) {
        vfs_release(node);
        return -EROFS;
    }
    result = vfs_check_perm(node, VFS_PERM_WRITE);
    if (result == 0) {
        if (node->ops && node->ops->truncate)
            result = vfs_truncate(node, length);
        else
            result = -EINVAL;
    }
    vfs_release(node);
    return result;
}

static int sys_ftruncate(int fd, const char *len_ptr, int unused) {
    uint64_t length;
    task_fd_t *tfd;
    vfs_node_t *node;
    int locked;
    int result;

    (void)unused;
    length = (uint64_t)(uintptr_t)len_ptr;
    if (length > INT64_MAX) return -EINVAL;
    if (!current_task) return -ESRCH;
    locked = task_fd_lock(current_task);
    tfd = task_fd_get(current_task, fd);
    if (!tfd || tfd->type != FD_TYPE_FILE || !tfd->node ||
        (tfd->flags & 3) == VFS_O_RDONLY) {
        task_fd_unlock(locked);
        return -EBADF;
    }
    node = tfd->node;
    if (VFS_GET_TYPE(node->flags) == VFS_DIRECTORY)
        result = -EISDIR;
    else if (vfs_get_mount_flags_for_node(node) & VFS_MS_RDONLY)
        result = -EROFS;
    else if (!node->ops || !node->ops->truncate)
        result = -EINVAL;
    else
        result = 0;
    if (result == 0) vfs_open(node, 0);
    task_fd_unlock(locked);
    if (result != 0) return result;
    result = vfs_truncate(node, length);
    vfs_close(node);
    return result;
}

#define FALLOC_FL_KEEP_SIZE 0x01
#define FALLOC_FL_PUNCH_HOLE 0x02

static int sys_fallocate(int fd, const char *mode_ptr, int64_t offset,
                         int64_t length) {
    int mode;
    task_fd_t *tfd;
    vfs_node_t *node;
    int result;
    int locked;

    mode = (int)(uintptr_t)mode_ptr;
    if (mode & ~(FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE))
        return -EOPNOTSUPP;
    if (offset < 0 || length <= 0) return -EINVAL;
    if (offset > INT64_MAX - length)
        return -EFBIG;
    if (!current_task) return -ESRCH;
    if ((mode & FALLOC_FL_PUNCH_HOLE) && !(mode & FALLOC_FL_KEEP_SIZE))
        return -EINVAL;
    locked = task_fd_lock(current_task);
    tfd = task_fd_get(current_task, fd);
    if (!tfd || tfd->type != FD_TYPE_FILE || !tfd->node ||
        (tfd->flags & 3) == VFS_O_RDONLY) {
        task_fd_unlock(locked);
        return -EBADF;
    }
    node = tfd->node;
    vfs_open(node, 0);
    task_fd_unlock(locked);
    if (VFS_GET_TYPE(node->flags) != VFS_FILE) {
        result = -EINVAL;
    } else if (vfs_get_mount_flags_for_node(node) & VFS_MS_RDONLY) {
        result = -EROFS;
    } else if (mode & FALLOC_FL_PUNCH_HOLE) {
        result = ramfs_zero_range(node, (uint64_t)offset, (uint64_t)length);
        if (result == RAMFS_ERR_NOSPC) result = -ENOSPC;
    } else {
        result = ramfs_allocate_range(node, (uint64_t)offset,
                                      (uint64_t)(offset + length),
                                      mode & FALLOC_FL_KEEP_SIZE);
    }
    vfs_close(node);
    return result;
}

static int sys_umask(int mask, const char *unused1, int unused2) {
    int old;

    (void)unused1; (void)unused2;
    if (!current_task) return -ESRCH;
    old = (int)current_task->creation_mask;
    current_task->creation_mask = (uint64_t)(mask & 0777);
    return old;
}

struct linux_dirent {
    unsigned long d_ino;
    unsigned long d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

static int sys_getdents(int fd, const char *dirp_ptr, int count) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    uint64_t dirp_addr;
    uint8_t *buf;
    int written;
    uint64_t dir_offset;
    uint64_t next_offset;
    size_t name_len;
    size_t reclen;
    size_t hdr;
    struct linux_dirent de;
    task_fd_t *tfd;
    vfs_node_t *node;
    dirent_t local_copy;
    const char *entry_name;
    int readdir_status;

    dirp_addr = (uint64_t)(uintptr_t)dirp_ptr;
    if (!current_task) return -ESRCH;
    if (!dirp_addr || dirp_addr >= KERNEL_VMA || dirp_addr < 0x1000) return -EFAULT;
    if (count <= 0) return -EINVAL;
    if (fd < 0 || fd >= current_task->fds_capacity) return -EBADF;
    if (!current_task->fds[fd].in_use) return -EBADF;

    tfd = &current_task->fds[fd];
    if (tfd->type != FD_TYPE_FILE || !tfd->node) return -EBADF;
    node = (vfs_node_t *)tfd->node;
    if (!vfs_node_ptr_sane(node)) return -EBADF;
    if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) return -ENOTDIR;

    buf = (uint8_t *)dirp_addr;
    written = 0;
    task_fd_io_begin(&io, tfd, NULL);
    dir_offset = task_fd_position_get(tfd);
    memset(&local_copy, 0, sizeof(local_copy));

    while (written < count) {
        next_offset = dir_offset;
        readdir_status = vfs_readdir_next_copy(node, &next_offset,
                                               &local_copy);
        if (readdir_status == VFS_READDIR_END) {
            dir_offset = next_offset;
            break;
        }
        if (readdir_status != 0) {
            task_fd_position_set(tfd, dir_offset);
            return written ? written : readdir_status;
        }
        if (next_offset <= dir_offset) {
            vfs_dirent_release_name(&local_copy);
            task_fd_position_set(tfd, dir_offset);
            return written ? written : -EIO;
        }

        entry_name = vfs_dirent_name(&local_copy);
        name_len = strlen(entry_name);
        if (name_len > UINT16_MAX - sizeof(struct linux_dirent) - 4) {
            vfs_dirent_release_name(&local_copy);
            task_fd_position_set(tfd, dir_offset);
            return written ? written : -EOVERFLOW;
        }
        reclen = sizeof(struct linux_dirent) + name_len + 1;
        reclen = (reclen + 3) & ~3;

        if (reclen > UINT16_MAX) {
            vfs_dirent_release_name(&local_copy);
            task_fd_position_set(tfd, dir_offset);
            return written ? written : -EOVERFLOW;
        }
        if (reclen > (size_t)(count - written)) {
            vfs_dirent_release_name(&local_copy);
            if (!written) return -EINVAL;
            break;
        }

        de.d_ino = local_copy.inode ? local_copy.inode : dir_offset + 1;
        de.d_off = next_offset;
        de.d_reclen = (unsigned short)reclen;

        if (local_copy.type == VFS_DIRECTORY) de.d_type = 4;
        else if (local_copy.type == VFS_FILE) de.d_type = 8;
        else if (local_copy.type == VFS_SYMLINK) de.d_type = 10;
        else if (local_copy.type == VFS_CHARDEVICE) de.d_type = 2;
        else if (local_copy.type == VFS_BLOCKDEVICE) de.d_type = 6;
        else if (local_copy.type == VFS_PIPE) de.d_type = 1;
        else if (local_copy.type == VFS_SOCKET) de.d_type = 12;
        else de.d_type = 0;

        hdr = offsetof(struct linux_dirent, d_name);
        if (copy_to_user(buf + written, &de, hdr) < 0 ||
            copy_to_user(buf + written + hdr, entry_name, name_len) < 0 ||
            clear_user(buf + written + hdr + name_len,
                       reclen - hdr - name_len) < 0) {
            vfs_dirent_release_name(&local_copy);
            task_fd_position_set(tfd, dir_offset);
            return written ? written : -EFAULT;
        }
        vfs_dirent_release_name(&local_copy);

        written += (int)reclen;
        dir_offset = next_offset;
    }

    task_fd_position_set(tfd, dir_offset);
    return written;
}

static int sys_rename(uint64_t oldpath_ptr, const char *newpath_ptr,
                      int unused) {
    (void)unused;
    return syscall_renameat(POSIX_AT_FDCWD,
                            (const char *)(uintptr_t)oldpath_ptr,
                            POSIX_AT_FDCWD, newpath_ptr);
}
static int sys_link(uint64_t oldpath_ptr, const char *newpath_ptr,
                    int unused) {
    (void)unused;
    return syscall_linkat(POSIX_AT_FDCWD,
                          (const char *)(uintptr_t)oldpath_ptr,
                          POSIX_AT_FDCWD, newpath_ptr, 0);
}
static int sys_symlink(uint64_t target_ptr, const char *linkpath_ptr,
                       int unused) {
    (void)unused;
    return syscall_symlinkat(target_ptr,
        (const char *)(intptr_t)POSIX_AT_FDCWD,
        (uint64_t)(uintptr_t)linkpath_ptr);
}
static int sys_readlink(uint64_t path_ptr, const char *buf_ptr,
                        int bufsiz) {
    if (bufsiz <= 0) return -EINVAL;
    return syscall_readlinkat(POSIX_AT_FDCWD,
        (const char *)(uintptr_t)path_ptr,
        (uint64_t)(uintptr_t)buf_ptr, (uint64_t)bufsiz);
}
static int sys_dup3(int oldfd, int newfd, int flags) {
    int locked;
    int ret;

    if (!current_task) return -ESRCH;
    if (oldfd == newfd || (flags & ~VFS_O_CLOEXEC)) return -EINVAL;
    locked = task_fd_lock_foreign(current_task);
    ret = fd_dup2(oldfd, newfd, flags);
    task_fd_unlock(locked);
    return ret;
}

static int sys_pipe2(int *pipefd, int flags) {
    int descriptors[2];
    int rfd;
    int wfd;
    int locked;
    pipe_t *p;

    if (!current_task) return -ESRCH;
    if (flags & ~(VFS_O_CLOEXEC | VFS_O_NONBLOCK)) return -EINVAL;
    if (!user_access_ok(pipefd, sizeof(descriptors), UACCESS_WRITE))
        return -EFAULT;
    user_access_end();
    p = (pipe_t *)kmalloc(sizeof(pipe_t));
    if (!p) return -ENOMEM;
    memset(p, 0, sizeof(pipe_t));
    waitq_init(&p->read_waitq);
    waitq_init(&p->write_waitq);
    spinlock_init(&p->lock);
    p->readers = 1;
    p->writers = 1;
    locked = task_fd_lock(current_task);
    rfd = fd_alloc();
    wfd = rfd >= 0 ? fd_alloc() : -1;
    if (wfd < 0) {
        if (rfd >= 0) task_fd_free(current_task, rfd);
        task_fd_unlock(locked);
        kfree(p);
        return -EMFILE;
    }
    fd_table[rfd].type = FD_TYPE_PIPE_R;
    fd_table[rfd].private_data = p;
    fd_table[wfd].type = FD_TYPE_PIPE_W;
    fd_table[wfd].private_data = p;
    fd_table[rfd].flags = flags | VFS_O_RDONLY;
    fd_table[wfd].flags = flags | VFS_O_WRONLY;
    descriptors[0] = rfd;
    descriptors[1] = wfd;
    if (copy_to_user(pipefd, descriptors, sizeof(descriptors)) != 0) {
        fd_release_entry(&fd_table[rfd]);
        fd_release_entry(&fd_table[wfd]);
        task_fd_unlock(locked);
        return -EFAULT;
    }
    task_fd_unlock(locked);
    return 0;
}

static int sys_fchdir(int fd) {
    char *resolved;
    vfs_node_t *node;
    task_fd_t *entry;
    int locked;
    int result;

    if (!current_task) return -ESRCH;
    locked = task_fd_lock(current_task);
    entry = task_fd_get(current_task, fd);
    if (!entry) {
        task_fd_unlock(locked);
        return -EBADF;
    }
    node = entry->node;
    if (!node || VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) {
        task_fd_unlock(locked);
        return -ENOTDIR;
    }
    vfs_open(node, 0);
    task_fd_unlock(locked);
    result = vfs_check_perm(node, VFS_PERM_EXEC);
    resolved = result == 0 ? vfs_get_path_alloc(node) : NULL;
    vfs_close(node);
    if (result < 0) return result;
    if (!resolved) return -ENOENT;
    result = task_set_cwd(current_task, resolved);
    kfree(resolved);
    return result == 0 ? 0 : -ENOMEM;
}

static int sys_fchmod(int fd, int mode) {
    if (fd < 0 || (task_fd_get(current_task, fd) && fd_table[fd].type == FD_TYPE_PATH))
        return -EBADF;
    return syscall_fchmodat2(fd, NULL, mode, 0x1000);
}

static int sys_fchown(int fd, int uid, int gid) {
    if (fd < 0 || (task_fd_get(current_task, fd) && fd_table[fd].type == FD_TYPE_PATH))
        return -EBADF;
    return syscall_fchownat(fd, NULL, uid, gid, 0x1000);
}

static int sync_fd(int fd, int data_only, int allow_fifo) {
    task_fd_t *tfd;
    vfs_node_t *node;
    int locked;
    int result;

    if (!current_task) return -ESRCH;
    locked = task_fd_lock(current_task);
    tfd = task_fd_get(current_task, fd);
    if (!tfd) {
        task_fd_unlock(locked);
        return -EBADF;
    }
    if ((tfd->type != FD_TYPE_FILE &&
         !(allow_fifo && FD_TYPE_IS_PIPE(tfd->type))) || !tfd->node) {
        task_fd_unlock(locked);
        return -EINVAL;
    }
    node = tfd->node;
    vfs_open(node, 0);
    task_fd_unlock(locked);
    result = vfs_sync_node(node, data_only);
    vfs_close(node);
    return result == 0 ? 0 : -EIO;
}

static int sys_sync_file_range(int fd, int64_t offset, int64_t count,
                               unsigned int flags) {
    task_fd_t *entry;
    vfs_node_t *node;
    vfs_mount_t *mount;
    uint64_t end;
    int locked;
    int result;

    if ((flags & ~7u) || offset < 0 || count < 0 || count > INT64_MAX - offset)
        return -EINVAL;
    locked = task_fd_lock(current_task);
    entry = task_fd_get(current_task, fd);
    if (!entry || entry->type == FD_TYPE_PATH) {
        task_fd_unlock(locked);
        return -EBADF;
    }
    node = entry->node;
    if (entry->type != FD_TYPE_FILE || !node || VFS_GET_TYPE(node->flags) != VFS_FILE) {
        task_fd_unlock(locked);
        return -ESPIPE;
    }
    vfs_pin(node);
    task_fd_unlock(locked);
    end = count ? (uint64_t)(offset + count) : node->length;
    if (end > node->length) end = node->length;
    result = 0;
    if (flags && (uint64_t)offset < end) {
        if (flags & 2u) result = pfa_writeback_file_range(node, (uint64_t)offset, end);
        mount = vfs_get_mount_for_node(node);
        if (!result && mount && mount->fs_type &&
            !strcmp(mount->fs_type->name, "ext4"))
            result = ext4_sync_file_range(node, (uint64_t)offset, end, flags);
    }
    vfs_unpin(node);
    return result;
}

static int sys_fsync(int fd) {
    return sync_fd(fd, 0, 0);
}

static int sys_fdatasync(int fd) {
    return sync_fd(fd, 1, 0);
}

static int sys_sync(int unused1, const char *unused2, int unused3) {
    int result;

    (void)unused1;
    (void)unused2;
    (void)unused3;
    result = vfs_sync_all(0);
    return result == 0 ? 0 : -EIO;
}

static int sys_syncfs(int fd, const char *unused1, int unused2) {
    (void)unused1;
    (void)unused2;
    return sync_fd(fd, 0, 1);
}

static int sys_flock(int fd, int operation) {
    task_fd_t *entry;
    task_fd_t held;
    int mode;
    int type;
    int result;
    int locked;

    if (!current_task) return -ESRCH;
    if (operation & ~(1 | 2 | 4 | 8)) return -EINVAL;
    mode = operation & ~4;
    if (mode != 1 && mode != 2 && mode != 8) return -EINVAL;
    type = mode == 1 ? F_RDLCK : mode == 2 ? F_WRLCK : F_UNLCK;
    locked = task_fd_lock(current_task);
    entry = task_fd_get(current_task, fd);
    if (!entry || entry->type != FD_TYPE_FILE || !entry->node) {
        task_fd_unlock(locked);
        return -EBADF;
    }
    held = *entry;
    result = task_fd_position_share(entry, &held);
    if (result == 0) vfs_open(held.node, 0);
    task_fd_unlock(locked);
    if (result < 0) return result;
    result = file_lock_set(held.node, held.identity, 0, UINT64_MAX,
                           type, FILE_LOCK_FLOCK, !(operation & 4));
    if (task_fd_position_release(&held)) file_flock_release(held.identity, held.node);
    vfs_close(held.node);
    return result;
}

struct iovec {
    void *iov_base;
    size_t iov_len;
};

#define RWF_NOAPPEND 0x20

static void positional_file_close(vfs_node_t **node) {
    if (*node) vfs_close(*node);
}

static int positional_file_io(int fd, const struct iovec *vectors, int count,
                              int64_t offset, int write, int noappend,
                              const struct iovec *single) {
    vfs_node_t *node __attribute__((cleanup(positional_file_close))) = NULL;
    task_fd_io_t append_io __attribute__((cleanup(task_fd_io_end))) = {0};
    uint8_t stack_buffer[512];
    uint8_t *data;
    uint8_t *buffer;
    task_fd_t *tfd;
    struct iovec iov;
    uint64_t position;
    uint64_t transferred;
    size_t total;
    size_t remaining;
    size_t chunk;
    size_t capacity;
    int append;
    int error;
    int locked;
    int i;

    if (!current_task) return -ESRCH;
    if (offset < 0 || count < 0) return -EINVAL;
    locked = task_fd_lock(current_task);
    tfd = task_fd_get(current_task, fd);
    if (!tfd) {
        task_fd_unlock(locked);
        return -EBADF;
    }
    if (FD_TYPE_IS_PIPE(tfd->type) || FD_TYPE_IS_PTY(tfd->type) ||
        tfd->type == FD_TYPE_STDIN || tfd->type == FD_TYPE_STDOUT ||
        tfd->type == FD_TYPE_STDERR || tfd->type == FD_TYPE_SOCKET) {
        task_fd_unlock(locked);
        return -ESPIPE;
    }
    if (tfd->type != FD_TYPE_FILE || !tfd->node ||
        (tfd->flags & 3) == (write ? VFS_O_RDONLY : VFS_O_WRONLY)) {
        task_fd_unlock(locked);
        return -EBADF;
    }
    node = tfd->node;
    vfs_open(node, 0);
    append = write && !noappend && (task_fd_status_flags(tfd) & VFS_O_APPEND);
    task_fd_unlock(locked);
    if (evdev_is_node(node)) return -ESPIPE;
    if (VFS_GET_TYPE(node->flags) == VFS_DIRECTORY) return -EISDIR;
    if (!count || (single && !single->iov_len)) return 0;
    if (!single) {
        if (!user_access_ok(vectors, (size_t)count * sizeof(iov), UACCESS_READ))
            return -EFAULT;
        user_access_end();
    }

    capacity = sizeof(stack_buffer);
    if (!single || single->iov_len > capacity) {
        data = slab_page_alloc(PAGE_SIZE);
        if (data) capacity = PAGE_SIZE;
    } else {
        data = NULL;
    }
    if (!data) data = stack_buffer;
    position = (uint64_t)offset;
    total = 0;
    error = 0;

    if (append) {
        remaining = INT32_MAX;
        for (i = 0; i < count && remaining; i++) {
            if (single) iov = *single;
            else if (copy_from_user(&iov, &vectors[i], sizeof(iov)) < 0) {
                error = -EFAULT;
                goto out;
            }
            chunk = iov.iov_len < remaining ? iov.iov_len : remaining;
            if (!user_access_ok(iov.iov_base, chunk, UACCESS_READ)) {
                error = -EFAULT;
                goto out;
            }
            user_access_end();
            remaining -= chunk;
        }
        task_fd_io_begin_node(&append_io, node);
        position = node->length;
    }

    for (i = 0; i < count && total < INT32_MAX; i++) {
        if (single) iov = *single;
        else if ((append ? copy_from_user_nofault(&iov, &vectors[i], sizeof(iov)) :
                           copy_from_user(&iov, &vectors[i], sizeof(iov))) < 0) {
            error = -EFAULT;
            break;
        }
        remaining = iov.iov_len;
        if (remaining > INT32_MAX - total) remaining = INT32_MAX - total;
        if (!remaining) continue;
        if (!append) {
            if (!user_access_ok(iov.iov_base, remaining,
                                write ? UACCESS_READ : UACCESS_WRITE)) {
                error = -EFAULT;
                break;
            }
            user_access_end();
        }
        buffer = iov.iov_base;
        while (remaining) {
            chunk = remaining < capacity ? remaining : capacity;
            if (write) {
                error = append ? copy_from_user_nofault(data, buffer, chunk) :
                                 copy_from_user(data, buffer, chunk);
                if (error < 0) goto out;
                transferred = vfs_write(node, position, chunk, data);
            } else {
                transferred = vfs_read(node, position, chunk, data);
                if (transferred && transferred <= chunk &&
                    copy_to_user(buffer, data, transferred) < 0) {
                    error = -EFAULT;
                    goto out;
                }
            }
            if (transferred > chunk) {
                error = (int64_t)transferred < 0 ? (int)transferred : -EIO;
                goto out;
            }
            position += transferred;
            total += transferred;
            if (transferred < chunk) goto out;
            remaining -= transferred;
            buffer += transferred;
        }
    }

out:
    if (data != stack_buffer) slab_page_free(data, PAGE_SIZE);
    return total ? (int)total : error;
}

static int sys_pread64(int fd, void *buf, size_t count, long long offset) {
    struct iovec iov = {buf, count};

    return positional_file_io(fd, NULL, 1, offset, 0, 0, &iov);
}

static int sys_pwrite64(int fd, const void *buf, size_t count, long long offset) {
    struct iovec iov = {(void *)buf, count};

    return positional_file_io(fd, NULL, 1, offset, 1, 0, &iov);
}

static int sys_preadv(int fd, const struct iovec *iov, int count,
                     uint32_t low, uint32_t high) {
    int64_t offset = (int64_t)((uint64_t)high << 32 | low);

    return positional_file_io(fd, iov, count, offset, 0, 0, NULL);
}

static int sys_pwritev(int fd, const struct iovec *iov, int count,
                      uint32_t low, uint32_t high) {
    int64_t offset = (int64_t)((uint64_t)high << 32 | low);

    return positional_file_io(fd, iov, count, offset, 1, 0, NULL);
}

static int sys_pwritev2(int fd, const struct iovec *iov, int count,
                       uint32_t low, uint32_t high, unsigned int flags) {
    int64_t offset = (int64_t)((uint64_t)high << 32 | low);

    if (flags & ~RWF_NOAPPEND) return -EOPNOTSUPP;
    if (offset == -1) return -EOPNOTSUPP;
    return positional_file_io(fd, iov, count, offset, 1,
                              (flags & RWF_NOAPPEND) != 0, NULL);
}

static int sys_copy_file_range(int fd_in, uint64_t off_in_ptr, int fd_out,
                               uint64_t off_out_ptr, uint64_t length,
                               unsigned int flags) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    task_fd_t *input_fd;
    task_fd_t *output_fd;
    vfs_node_t *input_node;
    vfs_node_t *output_node;
    int64_t input_offset_value;
    int64_t output_offset_value;
    uint64_t input_offset;
    uint64_t output_offset;
    uint64_t available;
    uint64_t limit;
    uint64_t window_size;
    uint64_t window_pages;
    uint64_t min_pages;
    uint64_t window_phys;
    uint8_t *window;
    uint8_t *view;
    uint8_t *scratch;
    uint64_t scratch_capacity;
    copy_transfer_session_t *session;
    uint64_t total;
    uint64_t request;
    uint64_t received;
    uint64_t consumed;
    uint64_t written;
    int error;
    int copy_error;

    if (flags != 0) return -EINVAL;
    if (!current_task) return -ESRCH;
    if (fd_in < 0 || fd_in >= current_task->fds_capacity) return -EBADF;
    if (fd_out < 0 || fd_out >= current_task->fds_capacity) return -EBADF;
    input_fd = &fd_table[fd_in];
    output_fd = &fd_table[fd_out];
    if (!input_fd->in_use || !output_fd->in_use) return -EBADF;
    if (input_fd->type != FD_TYPE_FILE ||
        output_fd->type != FD_TYPE_FILE) return -EBADF;
    if (!input_fd->node || !output_fd->node) return -EBADF;
    if ((input_fd->flags & 3) == VFS_O_WRONLY) return -EBADF;
    if ((output_fd->flags & 3) == VFS_O_RDONLY) return -EBADF;
    if (task_fd_status_flags(output_fd) & VFS_O_APPEND) return -EBADF;
    input_node = (vfs_node_t *)input_fd->node;
    output_node = (vfs_node_t *)output_fd->node;
    if (VFS_GET_TYPE(input_node->flags) != VFS_FILE ||
        VFS_GET_TYPE(output_node->flags) != VFS_FILE) return -EINVAL;
    if (input_node == output_node ||
        overlay_same_file(input_node, output_node)) return -EINVAL;
    if (vfs_get_mount_flags_for_node(output_node) & VFS_MS_RDONLY)
        return -EROFS;
    error = vfs_check_perm(input_node, VFS_PERM_READ);
    if (error < 0) return error;
    error = vfs_check_perm(output_node, VFS_PERM_WRITE);
    if (error < 0) return error;
    if (length == 0) return 0;

    if ((off_in_ptr && !user_access_ok((void *)(uintptr_t)off_in_ptr,
                                       sizeof(input_offset_value), UACCESS_READ | UACCESS_WRITE)) ||
        (off_out_ptr && !user_access_ok((void *)(uintptr_t)off_out_ptr,
                                        sizeof(output_offset_value), UACCESS_READ | UACCESS_WRITE))) {
        user_access_end();
        return -EFAULT;
    }
    user_access_end();
    task_fd_io_begin(&io, off_in_ptr ? NULL : input_fd,
                     off_out_ptr ? NULL : output_fd);
    if (off_in_ptr != 0) {
        if (copy_from_user(&input_offset_value,
                           (const void *)(uintptr_t)off_in_ptr,
                           sizeof(input_offset_value)) != 0)
            return -EFAULT;
        if (input_offset_value < 0) return -EINVAL;
        input_offset = (uint64_t)input_offset_value;
    } else {
        input_offset = task_fd_position_get(input_fd);
    }
    if (off_out_ptr != 0) {
        if (copy_from_user(&output_offset_value,
                           (const void *)(uintptr_t)off_out_ptr,
                           sizeof(output_offset_value)) != 0)
            return -EFAULT;
        if (output_offset_value < 0) return -EINVAL;
        output_offset = (uint64_t)output_offset_value;
    } else {
        output_offset = task_fd_position_get(output_fd);
    }
    if (input_offset >= input_node->length) return 0;
    available = input_node->length - input_offset;
    limit = length;
    if (limit > available) limit = available;
    if (limit > INT32_MAX) limit = INT32_MAX;
    if (output_offset + limit < output_offset) return -EOVERFLOW;

    window_size = vfs_transfer_window_size(input_node);
    if (window_size == 0) return -EIO;
    window_phys = 0;
    window_pages = 0;
    scratch = NULL;
    scratch_capacity = 0;
    session = NULL;
    if (vfs_transfer_reuse_supported(input_node))
        session = copy_transfer_acquire(current_task, output_node,
                                        window_size);
    if (session) {
        window = session->cache->data;
        scratch = session->cache->scratch;
        scratch_capacity = session->cache->scratch_capacity;
    } else {
        min_pages = (window_size + PAGE_SIZE - 1) / PAGE_SIZE;
        window_pages = (limit + PAGE_SIZE - 1) / PAGE_SIZE;
        if (window_pages > pfa_count_free() / 64)
            window_pages = pfa_count_free() / 64;
        if (window_pages < min_pages) window_pages = min_pages;
        while (!(window_phys = pfa_alloc_contiguous(window_pages)) &&
               window_pages > min_pages) {
            window_pages /= 2;
            if (window_pages < min_pages) window_pages = min_pages;
        }
        if (!window_phys) return -ENOMEM;
        window_size = window_pages * PAGE_SIZE;
        window = (uint8_t *)(uintptr_t)(window_phys + KERNEL_VMA);
    }
    total = 0;
    error = 0;
    while (total < limit) {
        request = limit - total;
        if (request > window_size) request = window_size;
        view = window;
        if (session) {
            received = vfs_transfer_read_view(input_node,
                                              input_offset + total,
                                              request, session->cache,
                                              &view);
            if (received == 0) {
                view = window;
                received = vfs_transfer_read(input_node,
                                             input_offset + total,
                                             request, window,
                                             window_size);
            }
        } else {
            received = vfs_transfer_read(input_node, input_offset + total,
                                         request, window, window_size);
        }
        if (received > request) received = request;
        if (received == 0) {
            error = -EIO;
            break;
        }
        consumed = 0;
        while (consumed < received) {
            if (session) {
                written = vfs_transfer_write(output_node,
                                             output_offset + total,
                                             received - consumed,
                                             view + consumed, scratch,
                                             scratch_capacity);
            } else {
                written = vfs_write(output_node, output_offset + total,
                                    received - consumed,
                                    window + consumed);
            }
            if (written == 0 || written > received - consumed) {
                error = (int64_t)written < 0 ? (int)written : -EIO;
                break;
            }
            consumed += written;
            total += written;
        }
        if (error != 0 || consumed < received) break;
        if (received < request) break;
    }
    if (window_phys) pfa_free_contiguous(window_phys, window_pages);
    if (session) copy_transfer_finish(session);

    input_offset_value = (int64_t)(input_offset + total);
    output_offset_value = (int64_t)(output_offset + total);
    if (!off_in_ptr) task_fd_position_set(input_fd, input_offset + total);
    if (!off_out_ptr) task_fd_position_set(output_fd, output_offset + total);
    copy_error = 0;
    if (off_in_ptr && copy_to_user((void *)(uintptr_t)off_in_ptr,
                                  &input_offset_value, sizeof(input_offset_value)) != 0)
        copy_error = -EFAULT;
    if (off_out_ptr && copy_to_user((void *)(uintptr_t)off_out_ptr,
                                   &output_offset_value, sizeof(output_offset_value)) != 0)
        copy_error = -EFAULT;
    if (total != 0) return (int)total;
    if (copy_error) return copy_error;
    if (error != 0) return error;
    return 0;
}


static int sys_readv(int fd, const struct iovec *iov, int iovcnt) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    uint64_t iov_addr;
    uint64_t iov_len;
    uint64_t base;
    uint64_t len;
    uint64_t vector_len;
    struct iovec local_iov;
    task_fd_t *entry;
    int total;
    int limit;
    int ret;
    int i;

    if (!current_task) return -ESRCH;
    if (fd < 0 || fd >= current_task->fds_capacity) return -EBADF;
    entry = task_fd_get(current_task, fd);
    if (!entry || entry->type == FD_TYPE_PIPE_W ||
        (entry->type == FD_TYPE_FILE &&
         (task_fd_status_flags(entry) & 3) == VFS_O_WRONLY)) return -EBADF;
    if (iovcnt < 0) return -EINVAL;
    if (!iovcnt) return 0;
    iov_addr = (uint64_t)iov;
    iov_len = (uint64_t)iovcnt * sizeof(struct iovec);
    if (iov_addr >= KERNEL_VMA || iov_addr < 0x1000) return -EFAULT;
    if (iov_addr + iov_len < iov_addr || iov_addr + iov_len >= KERNEL_VMA) return -EFAULT;
    if (!posix_user_range_mapped(iov_addr, iov_len)) return -EFAULT;

    if (FD_TYPE_IS_PIPE(entry->type) || entry->type == FD_TYPE_SOCKET) {
        if (entry->type == FD_TYPE_PIPE_W) return -EBADF;
        limit = FD_TYPE_IS_PIPE(entry->type) ? PIPE_CAPACITY : INT32_MAX;
        total = 0;
        for (i = 0; i < iovcnt && total < limit; i++) {
            if (copy_from_user(&local_iov, &iov[i], sizeof(local_iov)) < 0)
                return -EFAULT;
            len = local_iov.iov_len;
            if (len > (uint64_t)(limit - total)) len = limit - total;
            total += (int)len;
        }
        return total ? syscall_core_read_vectors(fd, iov, i, total) : 0;
    }
    task_fd_io_begin(&io, entry, NULL);
    total = 0;
    for (i = 0; i < iovcnt; i++) {
        if (copy_from_user(&local_iov,
                (const void *)(uintptr_t)(iov_addr +
                (uint64_t)i * sizeof(struct iovec)), sizeof(local_iov)) < 0)
            return total > 0 ? total : -EFAULT;
        if (local_iov.iov_len == 0) continue;
        base = (uint64_t)local_iov.iov_base;
        vector_len = (uint64_t)local_iov.iov_len;
        len = vector_len;
        if (len > 0x7FFFFFFFULL)
            return total > 0 ? total : -EINVAL;
        if (!base || base >= KERNEL_VMA || base < 0x1000)
            return total > 0 ? total : -EFAULT;
        if (base + len < base || base + len >= KERNEL_VMA)
            return total > 0 ? total : -EFAULT;
        if (len > (uint64_t)(0x7FFFFFFF - total))
            len = (uint64_t)(0x7FFFFFFF - total);
        if (len == 0) return total;

        ret = syscall_fd_read(fd, local_iov.iov_base, len);
        if (ret < 0) {
            if (total > 0) return total;
            return ret;
        }
        if (ret == 0) break;
        total += ret;
        if ((uint64_t)ret < len || len < vector_len) break;
    }
    return total;
}

struct linux_dirent64 {
    unsigned long long d_ino;
    long long d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

static int sys_getdents64(int fd, void *dirp, unsigned int count) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    uint64_t dirp_addr;
    uint8_t *buf;
    int written;
    uint64_t dir_offset;
    uint64_t next_offset;
    size_t name_len;
    size_t reclen;
    size_t hdr;
    struct linux_dirent64 de;
    task_fd_t *tfd;
    vfs_node_t *node;
    dirent_t local_copy;
    const char *entry_name;
    int readdir_status;

    dirp_addr = (uint64_t)dirp;
    if (!current_task) return -ESRCH;
    if (!dirp_addr || dirp_addr >= KERNEL_VMA || dirp_addr < 0x1000) return -EFAULT;
    if (count == 0) return -EINVAL;
    if (count > INT32_MAX) count = INT32_MAX;
    if (fd < 0 || fd >= current_task->fds_capacity) return -EBADF;
    if (!current_task->fds[fd].in_use) return -EBADF;

    tfd = &current_task->fds[fd];
    if (tfd->type != FD_TYPE_FILE || !tfd->node) return -EBADF;
    node = (vfs_node_t *)tfd->node;
    if (!vfs_node_ptr_sane(node)) return -EBADF;
    if (VFS_GET_TYPE(node->flags) != VFS_DIRECTORY) return -ENOTDIR;

    buf = (uint8_t *)dirp;
    written = 0;
    task_fd_io_begin(&io, tfd, NULL);
    dir_offset = task_fd_position_get(tfd);
    memset(&local_copy, 0, sizeof(local_copy));
    
    while ((unsigned int)written < count) {
        next_offset = dir_offset;
        readdir_status = vfs_readdir_next_copy(node, &next_offset,
                                               &local_copy);
        if (readdir_status == VFS_READDIR_END) {
            dir_offset = next_offset;
            break;
        }
        if (readdir_status != 0) {
            task_fd_position_set(tfd, dir_offset);
            return written ? written : readdir_status;
        }
        if (next_offset <= dir_offset) {
            vfs_dirent_release_name(&local_copy);
            task_fd_position_set(tfd, dir_offset);
            return written ? written : -EIO;
        }
        
        entry_name = vfs_dirent_name(&local_copy);
        name_len = strlen(entry_name);
        if (name_len > UINT16_MAX - sizeof(struct linux_dirent64) - 8) {
            vfs_dirent_release_name(&local_copy);
            task_fd_position_set(tfd, dir_offset);
            return written ? written : -EOVERFLOW;
        }
        reclen = sizeof(unsigned long long) + sizeof(long long) + sizeof(unsigned short) + sizeof(unsigned char) + name_len + 1;
        reclen = (reclen + 7) & ~7;
        
        if (reclen > UINT16_MAX) {
            vfs_dirent_release_name(&local_copy);
            task_fd_position_set(tfd, dir_offset);
            return written ? written : -EOVERFLOW;
        }
        if (reclen > (size_t)(count - (unsigned int)written)) {
            vfs_dirent_release_name(&local_copy);
            if (!written) return -EINVAL;
            break;
        }
        
        de.d_ino = local_copy.inode ? local_copy.inode : dir_offset + 1;
        de.d_off = next_offset;
        de.d_reclen = (unsigned short)reclen;
        
        if (local_copy.type == VFS_DIRECTORY) de.d_type = 4;
        else if (local_copy.type == VFS_FILE) de.d_type = 8;
        else if (local_copy.type == VFS_SYMLINK) de.d_type = 10;
        else if (local_copy.type == VFS_CHARDEVICE) de.d_type = 2;
        else if (local_copy.type == VFS_BLOCKDEVICE) de.d_type = 6;
        else if (local_copy.type == VFS_PIPE) de.d_type = 1;
        else if (local_copy.type == VFS_SOCKET) de.d_type = 12;
        else de.d_type = 0;
        
        hdr = offsetof(struct linux_dirent64, d_name);
        if (copy_to_user(buf + written, &de, hdr) < 0 ||
            copy_to_user(buf + written + hdr, entry_name, name_len) < 0 ||
            clear_user(buf + written + hdr + name_len,
                       reclen - hdr - name_len) < 0) {
            vfs_dirent_release_name(&local_copy);
            task_fd_position_set(tfd, dir_offset);
            return written ? written : -EFAULT;
        }
        vfs_dirent_release_name(&local_copy);
        
        written += (int)reclen;
        dir_offset = next_offset;
    }
    
    task_fd_position_set(tfd, dir_offset);
    return written;
}

struct kernel_statx_timestamp {
    int64_t tv_sec;
    uint32_t tv_nsec;
    uint32_t __pad;
};

struct kernel_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __spare0[1];
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct kernel_statx_timestamp stx_atime;
    struct kernel_statx_timestamp stx_btime;
    struct kernel_statx_timestamp stx_ctime;
    struct kernel_statx_timestamp stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t stx_mnt_id;
    uint32_t stx_dio_mem_align;
    uint32_t stx_dio_offset_align;
    uint64_t stx_subvol;
    uint32_t stx_atomic_write_unit_min;
    uint32_t stx_atomic_write_unit_max;
    uint32_t stx_atomic_write_segments_max;
    uint32_t __pad1[1];
    uint64_t __spare2[9];
};

static uint32_t statx_major(uint64_t dev) {
    return (uint32_t)(((dev >> 32) & 0xFFFFF000u) | ((dev >> 8) & 0xFFFu));
}

static uint32_t statx_minor(uint64_t dev) {
    return (uint32_t)(((dev >> 20) & 0xFFFFFFu) | (dev & 0xFFu));
}

static int sys_statx(int dirfd, const char *path, int flags,
                     unsigned int mask, struct kernel_statx *buf) {
    struct kernel_stat kst;
    struct kernel_statx out;
    int error;

    if ((mask & 0x80000000u) || (flags & 0x6000) == 0x6000)
        return -EINVAL;
    if (!buf) return -EFAULT;
    error = vfs_stat_path(dirfd, path, &kst, flags & ~0x6000);
    if (error < 0) return error;
    memset(&out, 0, sizeof(out));
    out.stx_mask = 0x7FFu;
    out.stx_blksize = (uint32_t)kst.st_blksize;
    out.stx_nlink = kst.st_nlink;
    out.stx_uid = kst.st_uid;
    out.stx_gid = kst.st_gid;
    out.stx_mode = (uint16_t)kst.st_mode;
    out.stx_ino = kst.st_ino;
    out.stx_size = (uint64_t)kst.st_size;
    out.stx_blocks = (uint64_t)kst.st_blocks;
    out.stx_atime.tv_sec = (int64_t)kst.st_atim.tv_sec;
    out.stx_atime.tv_nsec = (uint32_t)kst.st_atim.tv_nsec;
    out.stx_ctime.tv_sec = (int64_t)kst.st_ctim.tv_sec;
    out.stx_ctime.tv_nsec = (uint32_t)kst.st_ctim.tv_nsec;
    out.stx_mtime.tv_sec = (int64_t)kst.st_mtim.tv_sec;
    out.stx_mtime.tv_nsec = (uint32_t)kst.st_mtim.tv_nsec;
    out.stx_rdev_major = statx_major(kst.st_rdev);
    out.stx_rdev_minor = statx_minor(kst.st_rdev);
    out.stx_dev_major = statx_major(kst.st_dev);
    out.stx_dev_minor = statx_minor(kst.st_dev);
    if (copy_to_user(buf, &out, sizeof(out)) < 0) return -EFAULT;
    return 0;
}

static void sendfile_release_pipe(pipe_t **pipe) {
    if (*pipe) pipe_release_reference(*pipe, FD_TYPE_PIPE_W);
}

static int sys_sendfile(int out_fd, int in_fd, int64_t *offset_ptr,
                        size_t count) {
    task_fd_io_t io __attribute__((cleanup(task_fd_io_end))) = {0};
    task_fd_t *in_entry;
    task_fd_t *out_entry;
    vfs_node_t *in_node;
    vfs_node_t *out_node;
    pipe_t *pipe __attribute__((cleanup(sendfile_release_pipe))) = NULL;
    task_fd_t *pipe_entry;
    int locked;
    int socket_output;
    int nonblocking;
    uint8_t chunk[4096];
    uint64_t in_pos;
    uint64_t out_pos;
    uint64_t total;
    uint64_t want;
    uint64_t got;
    int64_t put;
    int64_t off_value;
    int error;

    if (!current_task) return -ESRCH;
    if (count == 0) return 0;
    if (count > INT32_MAX) count = INT32_MAX;
    if (in_fd < 0 || in_fd >= current_task->fds_capacity) return -EBADF;
    if (out_fd < 0 || out_fd >= current_task->fds_capacity) return -EBADF;
    in_entry = &fd_table[in_fd];
    out_entry = &fd_table[out_fd];
    if (!in_entry->in_use || !out_entry->in_use) return -EBADF;
    if (in_entry->type != FD_TYPE_FILE || !in_entry->node) return -EINVAL;
    if ((in_entry->flags & 3) == VFS_O_WRONLY) return -EBADF;
    in_node = in_entry->node;
    if (VFS_GET_TYPE(in_node->flags) != VFS_FILE) return -EINVAL;
    out_node = NULL;
    socket_output = out_entry->type == FD_TYPE_SOCKET;
    nonblocking = (task_fd_status_flags(out_entry) & VFS_O_NONBLOCK) != 0;
    if (out_entry->type == FD_TYPE_FILE) {
        if ((out_entry->flags & 3) == VFS_O_RDONLY) return -EBADF;
        if (task_fd_status_flags(out_entry) & VFS_O_APPEND) return -EINVAL;
        out_node = out_entry->node;
        if (!out_node || VFS_GET_TYPE(out_node->flags) != VFS_FILE ||
            in_node == out_node) return -EINVAL;
        if (vfs_get_mount_flags_for_node(out_node) & VFS_MS_RDONLY) return -EROFS;
        error = vfs_check_perm(out_node, VFS_PERM_WRITE);
        if (error < 0) return error;
    } else if (out_entry->type == FD_TYPE_PIPE_W || out_entry->type == FD_TYPE_PIPE_RW) {
        locked = task_fd_lock(current_task);
        pipe_entry = task_fd_get(current_task, out_fd);
        if (pipe_entry && (pipe_entry->type == FD_TYPE_PIPE_W ||
                           pipe_entry->type == FD_TYPE_PIPE_RW)) {
            pipe = pipe_entry->private_data;
            if (pipe) pipe_retain_reference(pipe, FD_TYPE_PIPE_W);
        }
        task_fd_unlock(locked);
        if (!pipe) return -EBADF;
    } else if (!socket_output) {
        return -EINVAL;
    }
    error = vfs_check_perm(in_node, VFS_PERM_READ);
    if (error < 0) return error;
    task_fd_io_begin(&io, offset_ptr ? NULL : in_entry, out_node ? out_entry : NULL);
    if (offset_ptr) {
        if (!user_access_ok(offset_ptr, sizeof(off_value), UACCESS_WRITE))
            return -EFAULT;
        user_access_end();
        if (copy_from_user(&off_value, offset_ptr, sizeof(off_value)) < 0)
            return -EFAULT;
        if (off_value < 0) return -EINVAL;
        in_pos = (uint64_t)off_value;
    } else {
        in_pos = task_fd_position_get(in_entry);
    }
    out_pos = out_node ? task_fd_position_get(out_entry) : 0;
    total = 0;
    while (total < count) {
        want = count - total;
        if (want > sizeof(chunk)) want = sizeof(chunk);
        if (in_node->length > 0) {
            if (in_pos + total >= in_node->length) break;
            if (want > in_node->length - (in_pos + total))
                want = in_node->length - (in_pos + total);
        }
        got = vfs_read(in_node, in_pos + total, want, chunk);
        if ((int64_t)got < 0) {
            if (total) break;
            return (int)got;
        }
        if (got > want) got = want;
        if (got == 0) break;
        if (pipe) {
            put = syscall_pipe_write_kernel(pipe, chunk, got,
                                            count <= PIPE_BUF_SIZE ? got : 0,
                                            nonblocking);
        } else if (socket_output) {
            put = socket_write(out_fd, chunk, (int)got);
        } else {
            put = (int64_t)vfs_write(out_node, out_pos + total, got, chunk);
        }
        if (put <= 0 || (uint64_t)put > got) {
            if (total > 0) break;
            if (put == -EPIPE) deliver_signal_to_task(current_task, 13);
            return put < 0 ? (int)put : -EIO;
        }
        total += (uint64_t)put;
        if ((uint64_t)put < got) break;
    }
    if (offset_ptr) {
        off_value = (int64_t)(in_pos + total);
        if (copy_to_user(offset_ptr, &off_value, sizeof(off_value)) < 0)
            return -EFAULT;
    } else {
        task_fd_position_set(in_entry, in_pos + total);
    }
    if (out_node) task_fd_position_set(out_entry, out_pos + total);
    return (int)total;
}

static int sys_pidfd_getfd(int pidfd, int targetfd, unsigned int flags) {
    pid_t pid;
    task_t *target;
    task_fd_t *source;
    task_fd_t copy;
    int newfd;
    int result;
    int locked;
    int target_locked;

    if (flags != 0) return -EINVAL;
    if (!current_task) return -ESRCH;
    if (targetfd < 0) return -EBADF;
    pid = pidfd_lookup(pidfd);
    if (pid < 0) return -EBADF;
    target = task_find_retain(pid);
    if (!target) return -EBADF;
    if (target != current_task && !creds_has_capability(current_task, 19) &&
        (current_task->uid != target->uid ||
         current_task->uid != target->euid ||
         current_task->uid != target->suid ||
         current_task->gid != target->gid ||
         current_task->gid != target->egid ||
         current_task->gid != target->sgid ||
         !creds_get_dumpable(target))) {
        task_release_ref(target);
        return -EPERM;
    }
    locked = task_fd_lock_foreign(current_task);
    target_locked = task_fd_lock(target);
    result = -EBADF;
    source = task_fd_get(target, targetfd);
    if (!source) goto out;
    result = -EINVAL;
    if (source->type == FD_TYPE_SOCKET) goto out;
    newfd = fd_alloc();
    result = -EMFILE;
    if (newfd < 0) goto out;
    source = task_fd_get(target, targetfd);
    copy = *source;
    copy.ref_count = 1;
    result = task_fd_position_share(source, &copy);
    if (result < 0) {
        task_fd_free(current_task, newfd);
        goto out;
    }
    fd_retain_entry(&copy, target != current_task);
    fd_table[newfd] = copy;
    result = newfd;
out:
    task_fd_unlock(target_locked);
    task_fd_unlock(locked);
    task_release_ref(target);
    return result;
}

void syscalls_posix_init(void) {
    mutex_init(&copy_transfer_lock);
    syscall_table_set(SYSCALL_DUP, (void *)(sys_dup));
    syscall_table_set(SYSCALL_DUP2, (void *)(sys_dup2));
    syscall_table_set(SYSCALL_DUP3, (void *)(sys_dup3));
    syscall_table_set(SYSCALL_PIPE, (void *)(sys_pipe));
    syscall_table_set(SYSCALL_PIPE2, (void *)(sys_pipe2));
    syscall_table_set(SYSCALL_STAT, (void *)(sys_stat));
    syscall_table_set(SYSCALL_FSTAT, (void *)(sys_fstat));
    syscall_table_set(SYSCALL_GETCWD, (void *)(sys_getcwd));
    syscall_table_set(SYSCALL_CHDIR, (void *)(sys_chdir));
    syscall_table_set(SYSCALL_CHROOT, (void *)(sys_chroot));
    syscall_table_set(SYSCALL_PIVOT_ROOT, (void *)(sys_pivot_root));
    syscall_table_set(SYSCALL_FCHDIR, (void *)(sys_fchdir));
    syscall_table_set(SYSCALL_ACCESS, (void *)(sys_access));
    syscall_table_set(SYSCALL_CLOCK_GETTIME, (void *)(sys_clock_gettime));
    syscall_table_set(SYSCALL_CLOCK_SETTIME, (void *)(sys_clock_settime));
    syscall_table_set(SYSCALL_SETTIMEOFDAY, (void *)(sys_settimeofday));
    syscall_table_set(SYSCALL_CLOCK_GETRES, (void *)(sys_clock_getres));
    syscall_table_set(SYSCALL_CLOCK_NANOSLEEP, (void *)(sys_clock_nanosleep));
    syscall_table_set(SYSCALL_GETTIMEOFDAY, (void *)(sys_gettimeofday));
    syscall_table_set(SYSCALL_EXECVE, (void *)(sys_execve));
    syscall_table_set(SYSCALL_EXECVEAT, (void *)(sys_execveat));
    syscall_table_set(SYSCALL_LSEEK, (void *)(sys_lseek_new));
    syscall_table_set(SYSCALL_FCNTL, (void *)(sys_fcntl));
    syscall_table_set(SYSCALL_TRUNCATE, (void *)(sys_truncate));
    syscall_table_set(SYSCALL_FTRUNCATE, (void *)(sys_ftruncate));
    syscall_table_set(SYSCALL_FALLOCATE, (void *)(sys_fallocate));
    syscall_table_set(SYSCALL_UMASK, (void *)(sys_umask));
    syscall_table_set(SYSCALL_RENAME, (void *)(sys_rename));
    syscall_table_set(SYSCALL_LINK, (void *)(sys_link));
    syscall_table_set(SYSCALL_SYMLINK, (void *)(sys_symlink));
    syscall_table_set(SYSCALL_READLINK, (void *)(sys_readlink));
    syscall_table_set(SYSCALL_GETDENTS, (void *)(sys_getdents));
    syscall_table_set(SYSCALL_GETDENTS64, (void *)(sys_getdents64));
    syscall_table_set(SYSCALL_FCHMOD, (void *)(sys_fchmod));
    syscall_table_set(SYSCALL_FCHOWN, (void *)(sys_fchown));
    syscall_table_set(SYSCALL_FSYNC, (void *)(sys_fsync));
    syscall_table_set(SYSCALL_FDATASYNC, (void *)(sys_fdatasync));
    syscall_table_set(SYSCALL_SYNC_FILE_RANGE, (void *)(sys_sync_file_range));
    syscall_table_set(SYSCALL_SYNC, (void *)(sys_sync));
    syscall_table_set(SYSCALL_SYNCFS, (void *)(sys_syncfs));
    syscall_table_set(SYSCALL_FLOCK, (void *)(sys_flock));
    syscall_table_set(SYSCALL_PREAD64, (void *)(sys_pread64));
    syscall_table_set(SYSCALL_PWRITE64, (void *)(sys_pwrite64));
    syscall_table_set(SYSCALL_PREADV, (void *)(sys_preadv));
    syscall_table_set(SYSCALL_PWRITEV, (void *)(sys_pwritev));
    syscall_table_set(SYSCALL_PWRITEV2, (void *)(sys_pwritev2));
    syscall_table_set(SYSCALL_COPY_FILE_RANGE,
                      (void *)(sys_copy_file_range));
    syscall_table_set(SYSCALL_STATX, (void *)(sys_statx));
    syscall_table_set(SYSCALL_SENDFILE, (void *)(sys_sendfile));
    syscall_table_set(SYSCALL_PIDFD_GETFD, (void *)(sys_pidfd_getfd));
    syscall_table_set(SYSCALL_READV, (void *)(sys_readv));
}
