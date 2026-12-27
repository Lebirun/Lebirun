#include "syscall_defs.h"
#include <lebirun/pit.h>
#include <lebirun/mouse.h>
#include <lebirun/evdev.h>

typedef unsigned long fd_mask;
#define NFDBITS (sizeof(fd_mask) * 8)
#define FD_WORDS(n) (((n) + NFDBITS - 1) / NFDBITS)

#define FD_ISSET_DYN(fd, bits) (((bits)[(fd) / NFDBITS] & (1UL << ((fd) % NFDBITS))) != 0)
#define FD_SET_DYN(fd, bits) ((bits)[(fd) / NFDBITS] |= (1UL << ((fd) % NFDBITS)))
#define FD_CLR_DYN(fd, bits) ((bits)[(fd) / NFDBITS] &= ~(1UL << ((fd) % NFDBITS)))

#define POLLIN     0x0001
#define POLLPRI    0x0002
#define POLLOUT    0x0004
#define POLLERR    0x0008
#define POLLHUP    0x0010
#define POLLNVAL   0x0020
#define POLLRDNORM 0x0040
#define POLLRDBAND 0x0080
#define POLLWRNORM 0x0100
#define POLLWRBAND 0x0200
#define POLLRDHUP  0x2000

extern volatile uint64_t tick_count;
extern int task_has_pending_signals(void);
extern uint64_t epoll_target_key(int fd);

static int select_interrupted(void) {
    return task_has_pending_signals();
}

static int check_fd_readable(int fd) {
    int con_id;
    vfs_node_t *node;
    uint64_t pipe_flags;
    pipe_t *pipe;
    int readable;

    if (fd < 0 || !current_task) return 0;

    if (!current_task->fds || fd >= current_task->fds_capacity) return 0;
    if (!current_task->fds[fd].in_use) {
        if (fd == 0) {
            con_id = (current_task->console_id >= 0) ? current_task->console_id : console_get_current();
            if (con_id < 0 || con_id >= console_get_count()) con_id = 0;
            return syscall_console_readable(con_id);
        }
        return 0;
    }
    if (current_task->fds[fd].type == FD_TYPE_STDIN) {
        con_id = (current_task->console_id >= 0) ? current_task->console_id : console_get_current();
        if (con_id < 0 || con_id >= console_get_count()) con_id = 0;
        return syscall_console_readable(con_id);
    }
    if (current_task->fds[fd].type == FD_TYPE_PIPE_R ||
        current_task->fds[fd].type == FD_TYPE_PIPE_RW) {
        pipe = (pipe_t *)current_task->fds[fd].private_data;
        if (!pipe) return 0;
        pipe_flags = pipe_lock_irqsave(pipe);
        readable = !pipe->read_reserved && (pipe->count > 0 || pipe->writers <= 0);
        pipe_unlock_irqrestore(pipe, pipe_flags);
        return readable;
    }
    if (current_task->fds[fd].type == FD_TYPE_FILE) {
        node = (vfs_node_t *)current_task->fds[fd].node;
        if (node && strcmp(vfs_node_name(node), "mice") == 0)
            return mouse_has_data() ? 1 : 0;
        if (evdev_is_node(node))
            return evdev_fd_has_data(&current_task->fds[fd]);
        return 1;
    }
    return 0;
}

static int check_fd_writable(int fd) {
    uint64_t pipe_flags;
    pipe_t *pipe;
    int writable;

    if (fd < 0 || !current_task) return 0;

    if (!current_task->fds || fd >= current_task->fds_capacity) return 0;
    if (!current_task->fds[fd].in_use) {
        if (fd == 1 || fd == 2) return 1;
        return 0;
    }
    if (current_task->fds[fd].type == FD_TYPE_STDOUT || current_task->fds[fd].type == FD_TYPE_STDERR) {
        return 1;
    }
    if (current_task->fds[fd].type == FD_TYPE_PIPE_W ||
        current_task->fds[fd].type == FD_TYPE_PIPE_RW) {
        pipe = (pipe_t *)current_task->fds[fd].private_data;
        if (!pipe) return 0;
        pipe_flags = pipe_lock_irqsave(pipe);
        writable = pipe->readers <= 0 || PIPE_CAPACITY - pipe->count >= PIPE_BUF_SIZE;
        pipe_unlock_irqrestore(pipe, pipe_flags);
        return writable;
    }
    if (current_task->fds[fd].type == FD_TYPE_FILE) {
        return 1;
    }
    return 0;
}

static uint64_t select_timeout_ticks(uint64_t seconds, uint64_t nanoseconds) {
    uint64_t frequency;
    uint64_t fraction;
    uint64_t remainder;

    frequency = pit_freq ? pit_freq : 1000;
    fraction = nanoseconds * (frequency / 1000000000);
    remainder = nanoseconds * (frequency % 1000000000);
    fraction += remainder / 1000000000 + (remainder % 1000000000 != 0);
    if (frequency && seconds > (UINT64_MAX - 1 - fraction) / frequency)
        return UINT64_MAX - 1;
    return seconds * frequency + fraction;
}

struct pollfd_k {
    int fd;
    short events;
    short revents;
};

static uint64_t *select_keys(fd_mask *read_set, fd_mask *write_set, fd_mask *except_set,
                             uint64_t words, int nfds, int *count) {
    uint64_t *keys;
    uint64_t word_index;
    fd_mask mask;
    int fd;
    size_t n;

    n = 0;
    for (word_index = 0; word_index < words; word_index++) {
        mask = read_set ? read_set[word_index] : 0;
        if (write_set) mask |= write_set[word_index];
        if (except_set) mask |= except_set[word_index];
        n += __builtin_popcountl(mask);
    }
    *count = 0;
    keys = n ? kmalloc(n * sizeof(*keys)) : NULL;
    for (word_index = 0; keys && word_index < words; word_index++) {
        mask = read_set ? read_set[word_index] : 0;
        if (write_set) mask |= write_set[word_index];
        if (except_set) mask |= except_set[word_index];
        for (; mask; mask &= mask - 1) {
            fd = (int)(word_index * NFDBITS) + __builtin_ctzl(mask);
            if (fd >= nfds) break;
            if (!(keys[*count] = epoll_target_key(fd))) {
                kfree(keys);
                keys = NULL;
                break;
            }
            (*count)++;
        }
    }
    if (!keys || !*count) {
        kfree(keys);
        *count = 0;
        return NULL;
    }
    return keys;
}

static int select_common(int nfds, uint64_t readfds_ptr,
                         uint64_t writefds_ptr, uint64_t exceptfds_ptr,
                         uint64_t timeout_ticks) {
    fd_mask stack_sets[32];
    fd_mask *sets;
    fd_mask *read_set;
    fd_mask *write_set;
    fd_mask *except_set;
    fd_mask *readfds;
    fd_mask *writefds;
    fd_mask *exceptfds;
    fd_mask read_word;
    fd_mask write_word;
    fd_mask except_word;
    fd_mask result_read_word;
    fd_mask result_write_word;
    fd_mask result_except_word;
    fd_mask bit_mask;
    fd_mask mask;
    uint64_t words;
    uint64_t set_bytes;
    uint64_t buffer_bytes;
    uint64_t word_index;
    uint64_t first_ready_word;
    uint64_t start_tick;
    int count;
    int fd;
    int bit;
    int descriptor_events;
    int locked;
    uint64_t ready_generation;
    uint64_t elapsed_ticks;
    uint64_t wait_ticks;
    uint64_t timer_deadline;
    uint64_t *keys;
    int key_count;

    readfds = (fd_mask *)readfds_ptr;
    writefds = (fd_mask *)writefds_ptr;
    exceptfds = (fd_mask *)exceptfds_ptr;
    if (nfds < 0) return -EINVAL;

    words = readfds || writefds || exceptfds ? FD_WORDS(nfds) : 0;
    set_bytes = words * sizeof(fd_mask);
    if (readfds) {
        if (!user_access_ok(readfds, set_bytes, UACCESS_READ | UACCESS_WRITE))
            return -EFAULT;
        user_access_end();
    }
    if (writefds) {
        if (!user_access_ok(writefds, set_bytes, UACCESS_READ | UACCESS_WRITE))
            return -EFAULT;
        user_access_end();
    }
    if (exceptfds) {
        if (!user_access_ok(exceptfds, set_bytes, UACCESS_READ | UACCESS_WRITE))
            return -EFAULT;
        user_access_end();
    }

    buffer_bytes = set_bytes * (!!readfds + !!writefds + !!exceptfds);
    sets = buffer_bytes <= sizeof(stack_sets) ? stack_sets : kmalloc(buffer_bytes);
    if (!sets) return -ENOMEM;
    read_set = readfds ? sets : NULL;
    write_set = writefds ? sets + (readfds ? words : 0) : NULL;
    except_set = exceptfds ? sets + words * (!!readfds + !!writefds) : NULL;
    count = -EFAULT;
    if ((readfds && copy_from_user(read_set, readfds, set_bytes) < 0) ||
        (writefds && copy_from_user(write_set, writefds, set_bytes) < 0) ||
        (except_set && copy_from_user(except_set, exceptfds, set_bytes) < 0))
        goto out;

    start_tick = tick_count;

    for (;;) {
        ready_generation = descriptor_ready_generation();
        timer_deadline = UINT64_MAX;
        first_ready_word = words;
        count = 0;

        locked = task_fd_lock(current_task);
        for (word_index = 0; word_index < words; word_index++) {
            read_word = read_set ? read_set[word_index] : 0;
            write_word = write_set ? write_set[word_index] : 0;
            except_word = except_set ? except_set[word_index] : 0;
            result_read_word = 0;
            result_write_word = 0;
            result_except_word = 0;
            for (mask = read_word | write_word | except_word; mask; mask &= mask - 1) {
                bit = __builtin_ctzl(mask);
                fd = (int)(word_index * NFDBITS) + bit;
                if (fd >= nfds) break;
                bit_mask = 1UL << bit;

                descriptor_events = event_descriptor_poll_deadline(
                    fd, (read_word & bit_mask) ? &timer_deadline : NULL);
                if (descriptor_events < 0 &&
                    (!task_fd_get(current_task, fd) ||
                     current_task->fds[fd].type == FD_TYPE_PATH)) {
                    task_fd_unlock(locked);
                    count = -EBADF;
                    goto out;
                }
                if ((read_word & bit_mask) &&
                    (descriptor_events < 0 ? check_fd_readable(fd) :
                     (descriptor_events & (POLLIN | POLLERR | POLLHUP)))) {
                    result_read_word |= bit_mask;
                    if (count < INT32_MAX) count++;
                }
                if ((write_word & bit_mask) &&
                    (descriptor_events < 0 ? check_fd_writable(fd) :
                     (descriptor_events & (POLLOUT | POLLERR)))) {
                    result_write_word |= bit_mask;
                    if (count < INT32_MAX) count++;
                }
                if ((except_word & bit_mask) && descriptor_events >= 0 &&
                    (descriptor_events & POLLPRI)) {
                    result_except_word |= bit_mask;
                    if (count < INT32_MAX) count++;
                }
            }
            if (count > 0) {
                if (first_ready_word == words) first_ready_word = word_index;
                if (read_set) read_set[word_index] = result_read_word;
                if (write_set) write_set[word_index] = result_write_word;
                if (except_set) except_set[word_index] = result_except_word;
            }
        }

        task_fd_unlock(locked);
        if (count > 0 || timeout_ticks == 0) {
            break;
        }

        if (timeout_ticks != UINT64_MAX && (tick_count - start_tick) >= timeout_ticks) {
            break;
        }

        if (select_interrupted()) {
            count = -EINTR;
            goto out;
        }
        wait_ticks = UINT64_MAX;
        if (timeout_ticks != UINT64_MAX) {
            elapsed_ticks = tick_count - start_tick;
            if (elapsed_ticks >= timeout_ticks) break;
            wait_ticks = timeout_ticks - elapsed_ticks;
        }
        wait_ticks = event_descriptor_wait_timeout(wait_ticks, timer_deadline);
        locked = task_fd_lock(current_task);
        keys = select_keys(read_set, write_set, except_set, words, nfds, &key_count);
        task_fd_unlock(locked);
        descriptor_ready_wait_owned_keys(ready_generation, wait_ticks, keys,
                                         key_count);
        if (select_interrupted()) {
            count = -EINTR;
            goto out;
        }
    }

    if (read_set) memset(read_set, 0, first_ready_word * sizeof(*sets));
    if (write_set) memset(write_set, 0, first_ready_word * sizeof(*sets));
    if (except_set) memset(except_set, 0, first_ready_word * sizeof(*sets));
    if ((readfds && copy_to_user(readfds, read_set, set_bytes) < 0) ||
        (writefds && copy_to_user(writefds, write_set, set_bytes) < 0) ||
        (except_set && copy_to_user(exceptfds, except_set, set_bytes) < 0))
        count = -EFAULT;

out:
    if (sets != stack_sets) kfree(sets);
    return count;
}

static int sys_select(int nfds, uint64_t readfds_ptr,
                      uint64_t writefds_ptr, uint64_t exceptfds_ptr,
                      uint64_t timeout_ptr, int unused) {
    struct kernel_timeval timeout_value;
    uint64_t timeout_ticks;
    uint64_t frequency;
    uint64_t start;
    uint64_t elapsed;
    int result;

    (void)unused;
    timeout_ticks = UINT64_MAX;
    if (timeout_ptr) {
        if (copy_from_user(&timeout_value,
                           (const void *)(uintptr_t)timeout_ptr,
                           sizeof(timeout_value)) < 0) return -EFAULT;
        if (timeout_value.tv_sec < 0 || timeout_value.tv_usec < 0 ||
            timeout_value.tv_usec >= 1000000) return -EINVAL;
        timeout_ticks = select_timeout_ticks(timeout_value.tv_sec,
                                             timeout_value.tv_usec * 1000);
    }
    start = tick_count;
    result = select_common(nfds, readfds_ptr, writefds_ptr, exceptfds_ptr,
                           timeout_ticks);
    if (timeout_ptr && (result >= 0 || result == -EINTR)) {
        elapsed = tick_count - start;
        if (elapsed >= timeout_ticks) {
            timeout_value.tv_sec = 0;
            timeout_value.tv_usec = 0;
        } else if (elapsed) {
            frequency = pit_freq ? pit_freq : 1000;
            timeout_ticks -= elapsed;
            timeout_value.tv_sec = timeout_ticks / frequency;
            timeout_value.tv_usec = timeout_ticks % frequency * 1000000 / frequency;
        }
        if (copy_to_user((void *)(uintptr_t)timeout_ptr, &timeout_value,
                         sizeof(timeout_value)) < 0) return -EFAULT;
    }
    return result;
}

static int sys_pselect6(int nfds, uint64_t readfds_ptr,
                        uint64_t writefds_ptr, uint64_t exceptfds_ptr,
                        uint64_t timeout_ptr, uint64_t sigmask_ptr) {
    struct kernel_timespec timeout_value;
    uint64_t timeout_ticks;
    int result;
    uint64_t old_mask;
    uint64_t mask;
    struct {
        uint64_t address;
        size_t size;
    } requested;

    timeout_ticks = UINT64_MAX;
    if (timeout_ptr) {
        if (copy_from_user(&timeout_value,
                           (const void *)(uintptr_t)timeout_ptr,
                           sizeof(timeout_value)) < 0) return -EFAULT;
        if (timeout_value.tv_sec < 0 || timeout_value.tv_nsec < 0 ||
            timeout_value.tv_nsec >= 1000000000) return -EINVAL;
        timeout_ticks = select_timeout_ticks(timeout_value.tv_sec,
                                             timeout_value.tv_nsec);
    }
    old_mask = signal_blocked_mask(current_task);
    if (sigmask_ptr) {
        if (copy_from_user(&requested, (void *)(uintptr_t)sigmask_ptr,
                            sizeof(requested)) < 0) return -EFAULT;
        if (requested.address) {
            if (requested.size != sizeof(mask)) return -EINVAL;
            if (copy_from_user(&mask, (void *)(uintptr_t)requested.address,
                                sizeof(mask)) < 0) return -EFAULT;
            result = signal_set_blocked_mask(current_task, mask);
            if (result < 0) return result;
        }
    }
    result = select_common(nfds, readfds_ptr, writefds_ptr, exceptfds_ptr,
                           timeout_ticks);
    if (sigmask_ptr && requested.address)
        signal_finish_wait_mask(old_mask, result);
    return result;
}


static uint64_t *poll_keys(const struct pollfd_k *fds, int nfds,
                           struct pollfd_k *chunk, int *count) {
    uint64_t *keys;
    uint64_t key;
    int i;
    int j;
    int n;
    int locked;

    *count = 0;
    keys = NULL;
    for (i = 0; i < nfds; i += n) {
        n = nfds - i < 32 ? nfds - i : 32;
        if (n != nfds && copy_from_user(chunk, &fds[i], (size_t)n * sizeof(*chunk)) < 0)
            goto unfiltered;
        locked = task_fd_lock(current_task);
        for (j = 0; j < n; j++) {
            if (chunk[j].fd < 0) continue;
            key = epoll_target_key(chunk[j].fd);
            if (!key) break;
            if (!keys) {
                keys = kmalloc((size_t)nfds * sizeof(*keys));
                if (!keys) break;
            }
            keys[(*count)++] = key;
        }
        task_fd_unlock(locked);
        if (j != n) goto unfiltered;
    }
    if (*count) return keys;

unfiltered:
    kfree(keys);
    *count = 0;
    return NULL;
}

static int poll_common(uint64_t fds_ptr, const char *nfds_ptr,
                       uint64_t timeout_ticks) {
    uint64_t addr;
    int nfds;
    struct pollfd_k *fds;
    struct pollfd_k chunk[32];
    struct pollfd_k value;
    uint64_t start_tick;
    int ready_count;
    int i;
    int j;
    int n;
    int curfd;
    int descriptor_events;
    int locked;
    uint64_t ready_generation;
    uint64_t elapsed_ticks;
    uint64_t wait_ticks;
    uint64_t timer_deadline;
    uint64_t *keys;
    uint64_t single_key;
    int key_count;

    addr = (uint64_t)fds_ptr;
    if (!current_task) return -ESRCH;
    if ((uintptr_t)nfds_ptr > INT32_MAX ||
        (uintptr_t)nfds_ptr > task_rlimit_get(current_task, 7, 0))
        return -EINVAL;
    nfds = (int)(uintptr_t)nfds_ptr;
    if (nfds != 0 && (!addr || addr >= KERNEL_VMA || addr < 0x1000))
        return -EFAULT;
    if ((uint64_t)nfds > SIZE_MAX / sizeof(struct pollfd_k) ||
        (uint64_t)nfds > SIZE_MAX / sizeof(*keys)) return -EINVAL;

    fds = (struct pollfd_k *)addr;
    if (!user_access_ok(fds, (size_t)nfds * sizeof(struct pollfd_k),
                        UACCESS_READ | UACCESS_WRITE)) return -EFAULT;
    user_access_end();
    start_tick = tick_count;

    for (;;) {
        ready_generation = descriptor_ready_generation();
        ready_count = 0;
        timer_deadline = UINT64_MAX;

        for (i = 0; i < nfds; i += n) {
            n = nfds - i < 32 ? nfds - i : 32;
            if (copy_from_user(chunk, &fds[i], (size_t)n * sizeof(value)) < 0) {
                return -EFAULT;
            }
            locked = task_fd_lock(current_task);
            for (j = 0; j < n; j++) {
                value = chunk[j];
                value.revents = 0;
                curfd = value.fd;

                if (curfd < 0) {
                    chunk[j] = value;
                    continue;
                }

                descriptor_events = event_descriptor_poll_deadline(
                    curfd, value.events & (POLLIN | POLLRDNORM) ?
                           &timer_deadline : NULL);
                if (descriptor_events >= 0) {
                    if ((value.events & (POLLIN | POLLRDNORM)) &&
                        (descriptor_events & POLLIN))
                        value.revents |= value.events & (POLLIN | POLLRDNORM);
                    if ((value.events & (POLLOUT | POLLWRNORM)) &&
                        (descriptor_events & POLLOUT))
                        value.revents |= value.events & (POLLOUT | POLLWRNORM);
                    value.revents |= value.events & descriptor_events & (POLLPRI | POLLRDHUP);
                    if (descriptor_events & POLLERR) value.revents |= POLLERR;
                    if (descriptor_events & POLLHUP) value.revents |= POLLHUP;
                    if (value.revents) ready_count++;
                    chunk[j] = value;
                    continue;
                }

                if (!current_task->fds || curfd >= current_task->fds_capacity ||
                    !current_task->fds[curfd].in_use ||
                    current_task->fds[curfd].type == FD_TYPE_PATH) {
                    value.revents = POLLNVAL;
                    ready_count++;
                    chunk[j] = value;
                    continue;
                }

                if (value.events & (POLLIN | POLLRDNORM)) {
                    if (check_fd_readable(curfd)) {
                        value.revents |= value.events & (POLLIN | POLLRDNORM);
                    }
                }

                if (value.events & (POLLOUT | POLLWRNORM)) {
                    if (check_fd_writable(curfd)) {
                        value.revents |= value.events & (POLLOUT | POLLWRNORM);
                    }
                }
                if (value.revents) ready_count++;
                chunk[j] = value;
            }
            task_fd_unlock(locked);
            if (copy_to_user(&fds[i], chunk, (size_t)n * sizeof(value)) < 0) {
                return -EFAULT;
            }
        }

        if (ready_count > 0 || timeout_ticks == 0) {
            break;
        }

        wait_ticks = UINT64_MAX;
        if (timeout_ticks != UINT64_MAX) {
            elapsed_ticks = tick_count - start_tick;
            if (elapsed_ticks >= timeout_ticks) {
                break;
            }
            wait_ticks = timeout_ticks - elapsed_ticks;
        }
        if (select_interrupted()) {
            return -EINTR;
        }
        single_key = 0;
        if (nfds == 1 && chunk[0].fd >= 0) {
            locked = task_fd_lock(current_task);
            single_key = epoll_target_key(chunk[0].fd);
            task_fd_unlock(locked);
            keys = NULL;
            key_count = 0;
        } else {
            keys = poll_keys(fds, nfds, chunk, &key_count);
        }
        if (timeout_ticks != UINT64_MAX) {
            elapsed_ticks = tick_count - start_tick;
            if (elapsed_ticks >= timeout_ticks) {
                kfree(keys);
                break;
            }
            wait_ticks = timeout_ticks - elapsed_ticks;
        }
        wait_ticks = event_descriptor_wait_timeout(wait_ticks, timer_deadline);
        if (single_key)
            descriptor_ready_wait_key(ready_generation, wait_ticks, single_key);
        else
            descriptor_ready_wait_owned_keys(ready_generation, wait_ticks, keys, key_count);
        if (select_interrupted()) {
            return -EINTR;
        }
    }

    return ready_count;
}

static int sys_poll(uint64_t fds_ptr, const char *nfds_ptr, int timeout) {
    uint64_t timeout_ticks;

    timeout_ticks = timeout < 0 ? UINT64_MAX :
                    select_timeout_ticks((uint64_t)timeout / 1000,
                                         (uint64_t)(timeout % 1000) * 1000000);
    return poll_common(fds_ptr, nfds_ptr, timeout_ticks);
}

static int sys_ppoll(uint64_t fds_ptr, const char *nfds_ptr,
                     uint64_t timeout_ptr, const uint64_t *sigmask,
                     size_t sigset_size) {
    uint64_t timeout_ticks;
    int result;
    uint64_t old_mask;
    uint64_t mask;
    uint64_t ts_addr;
    struct kernel_timespec timeout;

    ts_addr = (uint64_t)timeout_ptr;
    timeout_ticks = UINT64_MAX;
    if (ts_addr) {
        if (copy_from_user(&timeout, (const void *)ts_addr,
                           sizeof(timeout)) < 0) return -EFAULT;
        if (timeout.tv_sec < 0 || timeout.tv_nsec < 0 ||
            timeout.tv_nsec >= 1000000000) return -EINVAL;
        timeout_ticks = select_timeout_ticks(timeout.tv_sec, timeout.tv_nsec);
    }
    old_mask = signal_blocked_mask(current_task);
    if (sigmask) {
        if (sigset_size != sizeof(mask)) return -EINVAL;
        if (copy_from_user(&mask, sigmask, sizeof(mask)) < 0) return -EFAULT;
        result = signal_set_blocked_mask(current_task, mask);
        if (result < 0) return result;
    }
    result = poll_common(fds_ptr, nfds_ptr, timeout_ticks);
    if (sigmask) signal_finish_wait_mask(old_mask, result);
    return result;
}

void syscalls_select_init(void) {
    syscall_table_set(SYSCALL_SELECT, (void *)(sys_select));
    syscall_table_set(SYSCALL_PSELECT6, (void *)(sys_pselect6));
    syscall_table_set(SYSCALL_POLL, (void *)(sys_poll));
    syscall_table_set(SYSCALL_PPOLL, (void *)(sys_ppoll));
}
