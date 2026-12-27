#ifndef KERNEL_PIPE_H
#define KERNEL_PIPE_H

#include <lebirun/task.h>
#include <lebirun/spinlock.h>
#include <stdint.h>

#define PIPE_BUF_SIZE 4096
#define PIPE_CAPACITY 65536

typedef struct pipe {
    uint8_t *buffer;
    uint64_t buf_size;
    uint64_t read_pos;
    uint64_t write_pos;
    uint64_t count;
    uint64_t read_sequence;
    uint64_t write_sequence;
    int readers;
    int writers;
    int read_reserved;
    wait_queue_t read_waitq;
    wait_queue_t write_waitq;
    spinlock_t lock;
    struct vfs_node *named_node;
} pipe_t;

static inline uint64_t pipe_lock_irqsave(pipe_t *pipe) {
    uint64_t flags;

    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags) : : "memory");
    spin_lock(&pipe->lock);
    return flags;
}

static inline void pipe_unlock_irqrestore(pipe_t *pipe, uint64_t flags) {
    spin_unlock(&pipe->lock);
    __asm__ volatile("push %0; popf" : : "r"(flags) : "memory", "cc");
}

static inline void pipe_retain_reference(pipe_t *pipe, int type) {
    uint64_t flags;

    if (!pipe) return;
    flags = pipe_lock_irqsave(pipe);
    if (type == FD_TYPE_PIPE_R || type == FD_TYPE_PIPE_RW) pipe->readers++;
    if (type == FD_TYPE_PIPE_W || type == FD_TYPE_PIPE_RW) pipe->writers++;
    pipe_unlock_irqrestore(pipe, flags);
}

void pipe_release_reference(pipe_t *pipe, int type);
int pipe_has_hangup(pipe_t *pipe, uint64_t writer_opens);

#endif
