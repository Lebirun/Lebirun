#ifndef _LEBIRUN_PTY_H
#define _LEBIRUN_PTY_H

#include <stdint.h>
#include <stddef.h>
#include <lebirun/common.h>
#include <lebirun/tty.h>

typedef long ssize_t;

#define PTY_OPEN_FALLBACK -2
#define PTY_OPEN_NOCTTY -6

int pty_open_master(void);
int pty_open_slave(int master_fd);
int pty_path_supported(const char *path);
int pty_open_path(const char *path, int flags);
int pty_task_endpoint(int fd);
int pty_grant(int master_fd);
int pty_unlock(int master_fd);
int pty_name(int master_fd, char *buffer, size_t size);
int pty_retain_endpoint(int fd);

ssize_t pty_master_read(int fd, void *buf, size_t count);
ssize_t pty_master_write(int fd, const void *buf, size_t count);
typedef struct {
    uint64_t deadline;
    uint64_t input_sequence;
    uint64_t wait_ticks;
} pty_read_wait_t;

ssize_t pty_slave_read(int fd, void *buf, size_t count, pty_read_wait_t *wait);
ssize_t pty_slave_write(int fd, const void *buf, size_t count);
int pty_ioctl(int fd, unsigned long request, void *arg);

int pty_close_master(int fd);
int pty_close_slave(int fd);

int is_pty_master(int fd);
int is_pty_slave(int fd);
int pty_has_data_for_master(int fd);
int pty_has_data_for_slave(int fd);
int pty_can_write(int fd);
int pty_poll_events(int fd);
uint64_t pty_poll_sequence(int fd);
uint64_t pty_poll_key(int fd);

void pty_init(void);

#endif
