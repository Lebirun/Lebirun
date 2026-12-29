#include "syscall_defs.h"
#include <lebirun/task.h>
#include <lebirun/creds.h>
#include <stddef.h>
#include <lebirun/ring_copy.h>
#include <lebirun/pit.h>
#include <lebirun/timekeeping.h>
#include <lebirun/drivers/net/tcp.h>
#include <lebirun/drivers/net/udp.h>
#include <lebirun/drivers/net/net.h>

#if !CONFIG_DRIVER_NET
tcp_socket_t *tcp_socket_create(void) { return NULL; }
void tcp_socket_close(tcp_socket_t *sock) { (void)sock; }
int tcp_listen(uint16_t port, int backlog) { (void)port; (void)backlog; return -1; }
int tcp_update_listen(uint16_t port, int backlog) { (void)port; (void)backlog; return -1; }
void tcp_unlisten(uint16_t port) { (void)port; }
int tcp_accept_pending(uint16_t port) { (void)port; return 0; }
tcp_socket_t *tcp_accept(uint16_t port) { (void)port; return NULL; }
int tcp_connect(tcp_socket_t *sock, ipv4_addr_t dest, uint16_t port, uint64_t timeout_ms) {
    (void)sock; (void)dest; (void)port; (void)timeout_ms;
    return -1;
}
int tcp_connect_start(tcp_socket_t *sock, ipv4_addr_t dest, uint16_t port) {
    (void)sock; (void)dest; (void)port;
    return -1;
}
int tcp_send_mode(tcp_socket_t *sock, uint8_t *data, uint64_t len, int nonblocking, uint64_t timeout_ticks) {
    (void)sock; (void)data; (void)len; (void)nonblocking; (void)timeout_ticks;
    return -EIO;
}
int tcp_can_send(const tcp_socket_t *sock) { (void)sock; return 0; }
int tcp_receive_closed(const tcp_socket_t *sock) { (void)sock; return 0; }
int tcp_shutdown_write(tcp_socket_t *sock) { (void)sock; return -EIO; }
int tcp_recv(tcp_socket_t *sock, uint8_t *buffer, uint64_t len, uint64_t timeout_ms, int peek) {
    (void)sock; (void)buffer; (void)len; (void)timeout_ms; (void)peek;
    return -1;
}
int tcp_disconnect(tcp_socket_t *sock, uint64_t timeout_ms) {
    (void)sock; (void)timeout_ms;
    return -1;
}
udp_socket_t *udp_socket_create(ipv4_addr_t local_ip, uint16_t port, size_t recv_limit) {
    (void)local_ip;
    (void)port; (void)recv_limit; return NULL;
}
int udp_socket_create6(ipv6_addr_t addr, uint32_t scope, uint16_t port,
                       size_t limit, int v6only, udp_socket_t **result) {
    (void)addr; (void)scope; (void)port; (void)limit; (void)v6only; (void)result;
    return -EAFNOSUPPORT;
}
void udp_socket_set_peer(udp_socket_t *sock, ipv6_addr_t addr, uint32_t scope,
                         uint16_t port) {
    (void)sock; (void)addr; (void)scope; (void)port;
}
int udp_socket_send6(udp_socket_t *sock, ipv6_addr_t addr, uint32_t scope,
                      uint16_t port, uint8_t *data, uint64_t len) {
    (void)sock; (void)addr; (void)scope; (void)port; (void)data; (void)len;
    return -EAFNOSUPPORT;
}
int udp_socket_recv6(udp_socket_t *sock, uint8_t *buffer, uint64_t len,
                     ipv6_addr_t *from, uint32_t *scope, uint16_t *port,
                     uint64_t timeout_ms, int peek, uint64_t *full_len,
                     uint64_t *timestamp) {
    (void)timestamp;
    (void)sock; (void)buffer; (void)len; (void)from; (void)scope; (void)port;
    (void)timeout_ms; (void)peek; (void)full_len;
    return -EAFNOSUPPORT;
}
int udp_socket_pending(udp_socket_t *sock, uint64_t *length) {
    (void)sock; (void)length; return 0;
}
void udp_socket_close(udp_socket_t *sock) { (void)sock; }
int udp_socket_send(udp_socket_t *sock, ipv4_addr_t dest, uint16_t port, uint8_t *data, uint64_t len) {
    (void)sock; (void)dest; (void)port; (void)data; (void)len;
    return -1;
}
int udp_socket_recv(udp_socket_t *sock, uint8_t *buffer, uint64_t len, ipv4_addr_t *from_ip, uint16_t *from_port, uint64_t timeout_ms, int peek, uint64_t *full_len) {
    (void)sock; (void)buffer; (void)len; (void)from_ip; (void)from_port;
    (void)timeout_ms; (void)peek; (void)full_len;
    return -1;
}
void netif_poll_all(void) { }
netif_t *netif_get_default(void) { return NULL; }
netif_t *netif_find(const char *name) { (void)name; return NULL; }
netif_t *netif_find_index(uint32_t index) { (void)index; return NULL; }
netif_t *netif_find_ipv4(ipv4_addr_t ip) { (void)ip; return NULL; }
void icmp_register_error_hook(icmp_error_hook_t hook) { (void)hook; }
#endif

#define AF_UNSPEC   0
#define AF_UNIX     1
#define AF_LOCAL    AF_UNIX
#define AF_INET     2
#define AF_INET6    10

#define SOCK_STREAM    1
#define SOCK_DGRAM     2
#define SOCK_RAW       3
#define SOCK_SEQPACKET 5
#define SOCK_NONBLOCK  0x800
#define SOCK_CLOEXEC   0x80000

#define IPPROTO_IP   0
#define IPPROTO_IPV6 41
#define IPPROTO_TCP  6
#define IPPROTO_UDP  17

#define IP_TTL        2
#define IP_ADD_MEMBERSHIP 35
#define IP_DROP_MEMBERSHIP 36
#define TCP_NODELAY   1
#define TCP_CORK      3
#define TCP_FASTOPEN  23
#define TCP_USER_TIMEOUT 18
#define IPV6_V6ONLY   26
#define SO_TIMESTAMP  29
#define MSG_ZEROCOPY  0x4000000

#define SOL_SOCKET   1

#define SO_DEBUG        1
#define SO_REUSEADDR    2
#define SO_TYPE         3
#define SO_ERROR        4
#define SO_DONTROUTE    5
#define SO_BROADCAST    6
#define SO_SNDBUF       7
#define SO_RCVBUF       8
#define SO_KEEPALIVE    9
#define SO_OOBINLINE    10
#define SO_LINGER       13
#define SO_PASSCRED     16
#define SO_RCVTIMEO     20
#define SO_SNDTIMEO     21
#define SO_ACCEPTCONN   30
#define SO_PROTOCOL     38
#define SO_DOMAIN       39
#define SO_PEERCRED     17
#define SO_REUSEPORT    15

#define MSG_OOB       0x01
#define MSG_PEEK      0x02
#define MSG_DONTROUTE 0x04
#define MSG_DONTWAIT  0x40
#define MSG_NOSIGNAL  0x4000
#define MSG_WAITALL   0x100
#define MSG_TRUNC     0x20
#define MSG_EOR       0x80
#define MSG_CTRUNC    0x08
#define MSG_WAITFORONE 0x10000
#define MSG_CMSG_CLOEXEC 0x40000000

#define SHUT_RD   0
#define SHUT_WR   1
#define SHUT_RDWR 2

#define SCM_RIGHTS 1
#define SCM_CREDENTIALS 2

#define SOCKET_INIT_COUNT 1
#define SOCKET_BUF_SIZE 4096
#define BACKLOG_INIT_SIZE 8
#define UNIX_PATH_MAX 108

typedef unsigned int socklen_t;
typedef long ssize_t;

struct sockaddr_un {
    uint16_t sun_family;
    char sun_path[UNIX_PATH_MAX];
};

struct in_addr {
    uint32_t s_addr;
};

struct sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;
    struct in_addr sin_addr;
    char sin_zero[8];
};

struct in6_addr {
    uint8_t s6_addr[16];
};

struct sockaddr_in6 {
    uint16_t sin6_family;
    uint16_t sin6_port;
    uint32_t sin6_flowinfo;
    struct in6_addr sin6_addr;
    uint32_t sin6_scope_id;
};

typedef struct {
    union {
        struct sockaddr_un un;
        struct sockaddr_in in;
        struct sockaddr_in6 in6;
    } u;
    char nul;
} socket_addr_copy_t;

static int socket_copy_addr(socket_addr_copy_t *sa, const char *addr_ptr,
                            int addrlen) {
    memset(sa, 0, sizeof(*sa));
    if (!addr_ptr || addrlen <= 0) return 0;
    return copy_from_user(&sa->u, addr_ptr,
                          (size_t)addrlen < sizeof(sa->u) ?
                          (size_t)addrlen : sizeof(sa->u)) < 0 ? -EFAULT : 0;
}

struct iovec {
    void *iov_base;
    size_t iov_len;
};

struct msghdr {
    void *msg_name;
    socklen_t msg_namelen;
    struct iovec *msg_iov;
    int msg_iovlen;
    int msg_iov_padding;
    void *msg_control;
    socklen_t msg_controllen;
    int msg_control_padding;
    int msg_flags;
};

struct mmsghdr {
    struct msghdr msg_hdr;
    unsigned int msg_len;
};

_Static_assert(offsetof(struct mmsghdr, msg_len) == 56 &&
               sizeof(struct mmsghdr) == 64, "mmsghdr ABI");

struct timeval {
    long tv_sec;
    long tv_usec;
};

struct ucred {
    pid_t pid;
    uint32_t uid;
    uint32_t gid;
};

struct linger {
    int l_onoff;
    int l_linger;
};

typedef enum {
    SOCKSTATE_CLOSED = 0,
    SOCKSTATE_BOUND,
    SOCKSTATE_LISTENING,
    SOCKSTATE_CONNECTING,
    SOCKSTATE_CONNECTED
} sock_state_t;

struct cmsghdr {
    socklen_t cmsg_len;
    int cmsg_padding;
    int cmsg_level;
    int cmsg_type;
};

typedef struct socket_rights {
    struct socket_rights *next;
    uint64_t first;
    uint64_t end;
    int count;
    task_fd_t entries[];
} socket_rights_t;

typedef struct {
    uint64_t length;
    uint64_t timestamp;
} socket_record_t;

typedef struct {
    socket_rights_t *rights;
    uint64_t timestamp;
    int record;
    int truncated;
} socket_ancillary_t;

typedef struct pending_conn {
    uint64_t remote_addr;
    uint16_t remote_port;
    int valid;
    int peer_idx;
} pending_conn_t;

typedef struct {
    int in_use;
    int domain;
    int type;
    int protocol;
    uint64_t local_addr;
    uint16_t local_port;
    pid_t owner_pid;
    uint64_t remote_addr;
    ipv6_addr_t remote_ip6;
    uint32_t remote_scope;
    uint16_t remote_port;
    uint8_t *recv_buf;
    uint32_t recv_capacity;
    volatile uint32_t recv_lock;
    uint64_t recv_head;
    uint64_t recv_tail;
    int nonblocking;
    int descriptor_refs;
    int error;
    int shut_rd;
    int shut_wr;
    int so_reuseaddr;
    int so_reuseport;
    int so_keepalive;
    int so_broadcast;
    int so_sndbuf;
    int so_rcvbuf;
    int so_timestamp;
    int tcp_cork;
    int tcp_fastopen;
    int tcp_user_timeout;
    int msg_zerocopy;
    struct timeval so_rcvtimeo;
    struct timeval so_sndtimeo;
    struct linger so_linger;
    int so_passcred;
    int tcp_nodelay;
    int ip_ttl;
    int ipv6_v6only;
    int backlog_size;
    int backlog_count;
    int backlog_capacity;
    int peer_socket;
    pid_t peer_pid;
    uint32_t peer_uid;
    uint32_t peer_gid;
    int peer_write_closed;
    uint64_t read_sequence;
    uint64_t write_sequence;
    tcp_socket_t *tcp;
    udp_socket_t *udp;
    udp_mcast_t *ip_mcast;
    sock_state_t state;
    pending_conn_t *backlog;
    char *sun_path;
    uint8_t abstract_length;
    socket_rights_t *rights_head;
    socket_rights_t *rights_tail;
    uint64_t receive_position;
} socket_t;

static socket_t *sockets = NULL;
static int socket_capacity = 0;
static uint16_t next_ephemeral_port = 49152;
static spinlock_t socket_table_lock;

static socket_t *get_socket(int fd);
static void free_socket(int idx, int graceful);
int socket_restartable(int fd, int sending, int default_result) {
    socket_t *sock;
    struct timeval *timeout;

    spin_lock(&socket_table_lock);
    sock = get_socket(fd);
    if (sock) {
        timeout = sending ? &sock->so_sndtimeo : &sock->so_rcvtimeo;
        default_result = !timeout->tv_sec && !timeout->tv_usec;
    }
    spin_unlock(&socket_table_lock);
    return default_result;
}

int is_socket_fd(int fd);
extern int task_has_pending_signals(void);

static int socket_descriptor_index(const task_fd_t *descriptor) {
    uintptr_t encoded;

    if (!descriptor || !descriptor->in_use ||
        descriptor->type != FD_TYPE_SOCKET || !descriptor->private_data)
        return -1;
    encoded = (uintptr_t)descriptor->private_data;
    if (encoded == 0 || encoded - 1 > 0x7FFFFFFFUL) return -1;
    return (int)(encoded - 1);
}

static int socket_fd_index(task_t *task, int fd) {
    if (!task || !task->fds || fd < 0 || fd >= task->fds_capacity)
        return -1;
    return socket_descriptor_index(&task->fds[fd]);
}

static int socket_fd_alloc_from(int idx, int flags, int start) {
    task_fd_t *descriptor;
    int fd;

    if (!current_task || start < 0 || idx < 0 || idx >= socket_capacity ||
        !sockets[idx].in_use)
        return -EMFILE;
    fd = task_fd_alloc(current_task, start);
    if (fd < 0) return -EMFILE;
    descriptor = &current_task->fds[fd];
    descriptor->type = FD_TYPE_SOCKET;
    descriptor->flags = (uint64_t)flags;
    descriptor->private_data = (void *)(uintptr_t)(idx + 1);
    sockets[idx].descriptor_refs++;
    return fd;
}

static int socket_fd_alloc(int idx, int flags) {
    return socket_fd_alloc_from(idx, flags, 0);
}

static void socket_release_index(int idx, int graceful) {
    if (idx < 0 || idx >= socket_capacity || !sockets[idx].in_use) return;
    if (sockets[idx].descriptor_refs > 0) sockets[idx].descriptor_refs--;
    if (sockets[idx].descriptor_refs == 0) free_socket(idx, graceful);
}

static int socket_grow(void) {
    socket_t *new_arr;
    int new_cap;

    new_arr = krealloc_grow_array(sockets, socket_capacity, &new_cap,
                                  SOCKET_INIT_COUNT, sizeof(*new_arr));
    if (!new_arr) return -1;
    sockets = new_arr;
    socket_capacity = new_cap;
    return 0;
}

static int alloc_socket(void) {
    int i;

    for (i = 0; i < socket_capacity; i++) {
        if (!sockets[i].in_use) goto found;
    }
    if (socket_grow() < 0) return -1;
    i = socket_capacity / 2;
found:
    memset(&sockets[i], 0, sizeof(socket_t));
    sockets[i].in_use = 1;
    sockets[i].owner_pid = current_task ? current_task->pid : 0;
    sockets[i].so_sndbuf = SOCKET_BUF_SIZE;
    sockets[i].so_rcvbuf = SOCKET_BUF_SIZE;
    sockets[i].ip_ttl = 64;
    sockets[i].ipv6_v6only = 0;
    sockets[i].peer_socket = -1;
    return i;
}

static void socket_release_pending_fd(task_fd_t *fd) {
    pipe_t *pipe;
    int endpoint;
    int socket_idx;
    int last;

    if (!fd || !fd->in_use) return;
    last = task_fd_position_release(fd);
    if (fd->type == FD_TYPE_PATH) {
        vfs_unpin(fd->node);
    } else if (fd->type == FD_TYPE_FILE && fd->node) {
        if (last) file_flock_release(fd->identity, fd->node);
        vfs_close((vfs_node_t *)fd->node);
    } else if (event_descriptor_is_entry(fd)) {
        event_descriptor_release(fd);
    } else if (FD_TYPE_IS_PTY(fd->type) && fd->private_data) {
        endpoint = (int)(uintptr_t)fd->private_data;
        if (fd->type == FD_TYPE_PTY_MASTER)
            pty_close_master(endpoint);
        else
            pty_close_slave(endpoint);
    } else if (FD_TYPE_IS_PIPE(fd->type) && fd->private_data) {
        pipe = (pipe_t *)fd->private_data;
        pipe_release_reference(pipe, fd->type);
    } else if (fd->type == FD_TYPE_SOCKET && fd->private_data) {
        socket_idx = (int)((uintptr_t)fd->private_data - 1);
        socket_release_index(socket_idx, 0);
    }
    memset(fd, 0, sizeof(task_fd_t));
}

static void socket_free_rights_locked(socket_rights_t *rights) {
    int i;

    if (!rights) return;
    for (i = 0; i < rights->count; i++)
        socket_release_pending_fd(&rights->entries[i]);
    kfree(rights);
}

static void socket_free_rights(socket_rights_t **rights) {
    if (!*rights) return;
    spin_lock(&socket_table_lock);
    socket_free_rights_locked(*rights);
    spin_unlock(&socket_table_lock);
}

static void socket_free_ancillary(socket_ancillary_t *ancillary) {
    socket_free_rights(&ancillary->rights);
}

static int socket_copy_pending_fd(task_fd_t *source, task_fd_t *copy) {
    int index;

    *copy = *source;
    if (task_fd_position_share(source, copy) < 0) {
        memset(copy, 0, sizeof(*copy));
        return -ENOMEM;
    }
    if (source->type == FD_TYPE_FILE && source->node)
        vfs_open(source->node, 0);
    if (source->type == FD_TYPE_PATH) vfs_pin(source->node);
    if (event_descriptor_is_entry(source)) event_descriptor_retain(source, 1);
    if (FD_TYPE_IS_PTY(source->type))
        pty_retain_endpoint((int)(uintptr_t)source->private_data);
    if (FD_TYPE_IS_PIPE(source->type) && source->private_data)
        pipe_retain_reference((pipe_t *)source->private_data, source->type);
    if (source->type == FD_TYPE_SOCKET && source->private_data) {
        index = (int)((uintptr_t)source->private_data - 1);
        if (index >= 0 && index < socket_capacity && sockets[index].in_use)
            sockets[index].descriptor_refs++;
    }
    return 0;
}

static int socket_collect_rights(int fd, const struct msghdr *msg,
                                 const struct cmsghdr *cmsg, socket_rights_t **result) {
    socket_rights_t *rights;
    socket_t *sock;
    task_fd_t *source;
    int *fds;
    int count;
    int i;
    int error;
    int locked;
    size_t bytes;

    if (cmsg->cmsg_len < sizeof(*cmsg) || cmsg->cmsg_len > msg->msg_controllen)
        return -EINVAL;
    bytes = cmsg->cmsg_len - sizeof(*cmsg);
    if (bytes % sizeof(int) || bytes / sizeof(int) > 253) return -EINVAL;
    if (!bytes) return 0;
    count = (int)(bytes / sizeof(int));
    rights = kmalloc(sizeof(*rights) + (size_t)count * sizeof(task_fd_t));
    fds = kmalloc(bytes);
    if (!rights || !fds) {
        kfree(rights);
        kfree(fds);
        return -ENOMEM;
    }
    rights->count = 0;
    rights->next = NULL;
    if (copy_from_user(fds, (const uint8_t *)msg->msg_control + sizeof(*cmsg), bytes) < 0) {
        kfree(rights);
        kfree(fds);
        return -EFAULT;
    }
    locked = task_fd_lock(current_task);
    spin_lock(&socket_table_lock);
    sock = get_socket(fd);
    error = !sock ? -EBADF : sock->domain != AF_UNIX ? -EOPNOTSUPP : 0;
    for (i = 0; !error && i < count; i++) {
        source = task_fd_get(current_task, fds[i]);
        if (!source || source->type == FD_TYPE_EPOLL) {
            error = -EBADF;
        } else {
            error = socket_copy_pending_fd(source, &rights->entries[i]);
            if (!error) rights->count++;
        }
    }
    if (error) socket_free_rights_locked(rights);
    else *result = rights;
    spin_unlock(&socket_table_lock);
    task_fd_unlock(locked);
    kfree(fds);
    return error;
}

static void free_socket(int idx, int graceful) {
    int i;
    int peer_idx;
    socket_t *sock;
    socket_t *peer;
    socket_rights_t *rights;

    if (idx < 0 || idx >= socket_capacity || !sockets[idx].in_use) return;
    sock = &sockets[idx];
    while ((rights = sock->rights_head)) {
        sock->rights_head = rights->next;
        socket_free_rights_locked(rights);
    }
    sock->rights_tail = NULL;
    if (sock->domain == AF_UNIX) {
        for (i = 0; i < sock->backlog_capacity; i++) {
            if (!sock->backlog[i].valid) continue;
            peer_idx = sock->backlog[i].peer_idx;
            if (peer_idx != idx) free_socket(peer_idx, 0);
        }
    }
    if (sock->peer_socket >= 0 && sock->peer_socket < socket_capacity) {
        peer = &sockets[sock->peer_socket];
        if (peer->in_use && peer->peer_socket == idx) {
            peer->peer_socket = -1;
        }
    }
    if (sock->tcp) {
        if (graceful) tcp_disconnect(sock->tcp, 1000);
        tcp_socket_close(sock->tcp);
    }
    if (sock->state == SOCKSTATE_LISTENING && sock->domain == AF_INET &&
        sock->type == SOCK_STREAM)
        tcp_unlisten(sock->local_port);
    if (sock->udp) udp_socket_close(sock->udp);
    while (sock->ip_mcast) {
        udp_mcast_t *dead = sock->ip_mcast;
        sock->ip_mcast = dead->next;
        kfree(dead);
    }
    kfree(sock->recv_buf);
    kfree(sock->backlog);
    kfree(sock->sun_path);
    memset(sock, 0, sizeof(*sock));
}

static void socket_reclaim_storage(void) {
    int new_capacity;
    socket_t *new_sockets;

    new_capacity = socket_capacity;
    while (new_capacity > 0 && !sockets[new_capacity - 1].in_use)
        new_capacity--;
    if (new_capacity == socket_capacity) return;
    if (new_capacity == 0) {
        kfree(sockets);
        sockets = NULL;
        socket_capacity = 0;
        return;
    }
    new_sockets = (socket_t *)krealloc(
        sockets, (size_t)new_capacity * sizeof(socket_t));
    if (!new_sockets) return;
    sockets = new_sockets;
    socket_capacity = new_capacity;
}

static void socket_drop_operation(int *index) {
    if (*index < 0) return;
    spin_lock(&socket_table_lock);
    socket_release_index(*index, 1);
    if (!sockets[*index].in_use) socket_reclaim_storage();
    spin_unlock(&socket_table_lock);
}

void socket_close_task(task_t *task) {
    task_t *running;
    uint8_t pinned;
    int i;
    int locked;
    int idx;

    if (!task || !task->fds) return;
    locked = task_fd_lock(task);
    running = current_task;
    pinned = running ? running->kernel_cpu_pinned : 0;
    if (running && !pinned) {
        for (;;) {
            running->kernel_cpu_pinned = 1;
            if (spin_trylock(&socket_table_lock)) break;
            running->kernel_cpu_pinned = 0;
            cpu_relax();
        }
    } else {
        spin_lock(&socket_table_lock);
    }
    for (i = 0; i < task->fds_capacity; i++) {
        if (!task->fds[i].in_use || task->fds[i].type != FD_TYPE_SOCKET)
            continue;
        idx = socket_fd_index(task, i);
        memset(&task->fds[i], 0, sizeof(task_fd_t));
        socket_release_index(idx, 0);
    }
    socket_reclaim_storage();
    spin_unlock(&socket_table_lock);
    if (running) running->kernel_cpu_pinned = pinned;
    task_fd_unlock(locked);
    descriptor_ready_notify();
}

void socket_close_cloexec(task_t *task) {
    int i;
    int idx;

    if (!task || !task->fds) return;
    spin_lock(&socket_table_lock);
    for (i = 3; i < task->fds_capacity; i++) {
        if (!task->fds[i].in_use || task->fds[i].type != FD_TYPE_SOCKET ||
            !(task->fds[i].flags & VFS_O_CLOEXEC))
            continue;
        idx = socket_fd_index(task, i);
        memset(&task->fds[i], 0, sizeof(task_fd_t));
        socket_release_index(idx, 0);
    }
    socket_reclaim_storage();
    spin_unlock(&socket_table_lock);
    descriptor_ready_notify();
}

static ipv4_addr_t socket_ipv4_from_addr(uint32_t addr)
{
    return u32_to_ipv4(ntohl(addr));
}

static uint32_t socket_addr_from_ipv4(ipv4_addr_t ip)
{
    return htonl(ipv4_to_u32(ip));
}

static socket_t *get_socket(int fd) {
    int idx;

    idx = socket_fd_index(current_task, fd);
    if (idx < 0 || idx >= socket_capacity) return NULL;
    if (!sockets[idx].in_use) return NULL;
    return &sockets[idx];
}

#define SOCKET_KEY(i) (0x534F434B00000000ULL | (uint64_t)(i))

static uint64_t socket_read_key(socket_t *sock) {
    int idx;

    idx = sock->peer_socket;
    if (idx < 0 || idx >= socket_capacity || !sockets[idx].in_use ||
        sockets[idx].peer_socket != (int)(sock - sockets)) return 0;
    return SOCKET_KEY(idx);
}

uint64_t socket_poll_key(int fd) {
    socket_t *sock;
    uint64_t key;

    spin_lock(&socket_table_lock);
    sock = get_socket(fd);
    key = sock && sock->domain == AF_UNIX ? SOCKET_KEY(sock - sockets) : 0;
    spin_unlock(&socket_table_lock);
    return key;
}

void socket_retain_task_fd(task_fd_t *descriptor) {
    int idx;

    spin_lock(&socket_table_lock);
    idx = socket_descriptor_index(descriptor);
    if (idx >= 0 && idx < socket_capacity && sockets[idx].in_use)
        sockets[idx].descriptor_refs++;
    spin_unlock(&socket_table_lock);
}

void socket_release_task_fd(task_fd_t *descriptor) {
    int idx;

    if (!descriptor) return;
    spin_lock(&socket_table_lock);
    idx = socket_descriptor_index(descriptor);
    memset(descriptor, 0, sizeof(*descriptor));
    socket_release_index(idx, 1);
    socket_reclaim_storage();
    spin_unlock(&socket_table_lock);
    descriptor_ready_notify();
}

static uint16_t alloc_ephemeral_port(void) {
    uint16_t port;

    port = next_ephemeral_port++;
    if (port == UINT16_MAX) next_ephemeral_port = 49152;
    return port;
}

static size_t recv_buf_used(socket_t *sock) {
    return sock->recv_tail - sock->recv_head;
}

static void socket_recv_lock(socket_t *sock) {
    while (__sync_lock_test_and_set(&sock->recv_lock, 1)) {
        while (sock->recv_lock) {
            __asm__ volatile("pause" ::: "memory");
        }
    }
}

static void socket_recv_unlock(socket_t *sock) {
    __sync_lock_release(&sock->recv_lock);
}

static size_t recv_buf_free(socket_t *sock) {
    size_t used;

    used = recv_buf_used(sock);
    if (used >= (size_t)sock->so_rcvbuf) return 0;
    return (size_t)sock->so_rcvbuf - used;
}

static int socket_reserve_buffer(uint8_t **buffer, uint32_t *capacity,
                                 uint64_t *head, uint64_t *tail,
                                 size_t additional, uint32_t limit) {
    uint64_t used;
    uint64_t required;
    uint32_t new_capacity;
    uint8_t *new_buffer;

    used = *tail - *head;
    if (used > limit) return -ENOMEM;
    if (additional > limit - used) return -ENOMEM;
    required = used + additional;
    if (required <= *capacity) return 0;
    new_capacity = *capacity > limit / 2 ? limit : *capacity * 2;
    if (new_capacity < required) new_capacity = (uint32_t)required;
    new_buffer = kmalloc(new_capacity);
    if (!new_buffer && new_capacity > required) {
        new_capacity = (uint32_t)required;
        new_buffer = kmalloc(new_capacity);
    }
    if (!new_buffer) return -ENOMEM;
    ring_copy_out(new_buffer, *buffer, *capacity, *head, used);
    kfree(*buffer);
    *buffer = new_buffer;
    *capacity = new_capacity;
    *head = 0;
    *tail = used;
    return 0;
}

static int socket_ensure_recv_buf(socket_t *sock, size_t additional) {
    return socket_reserve_buffer(&sock->recv_buf, &sock->recv_capacity,
                                 &sock->recv_head, &sock->recv_tail,
                                 additional, (uint32_t)sock->so_rcvbuf);
}

static void socket_release_empty_recv_buffer(socket_t *sock) {
    uint64_t used;

    if (!sock) return;
    used = sock->recv_tail - sock->recv_head;
    if (used != 0) return;
    kfree(sock->recv_buf);
    sock->recv_buf = NULL;
    sock->recv_capacity = 0;
    sock->recv_head = 0;
    sock->recv_tail = 0;
}

static int recv_buf_write(socket_t *sock, const void *data, size_t len,
                          socket_rights_t **rights_ptr) {
    size_t space;
    size_t amount;
    size_t header;
    socket_record_t record;
    socket_rights_t *rights;

    socket_recv_lock(sock);
    space = recv_buf_free(sock);
    header = sock->type == SOCK_STREAM ? 0 : sizeof(record);
    if (header && (len > SIZE_MAX - header || len + header > space)) {
        socket_recv_unlock(sock);
        return -EAGAIN;
    }
    amount = header ? len : (len < space ? len : space);
    if (amount + header && socket_ensure_recv_buf(sock, amount + header) < 0) {
        socket_recv_unlock(sock);
        return -ENOMEM;
    }
    record.length = len;
    record.timestamp = header ? timekeeping_realtime_ns() : 0;
    if ((header || amount) && rights_ptr && (rights = *rights_ptr)) {
        rights->first = sock->receive_position + recv_buf_used(sock);
        rights->end = rights->first + header + amount;
        if (sock->rights_tail) sock->rights_tail->next = rights;
        else sock->rights_head = rights;
        sock->rights_tail = rights;
        *rights_ptr = NULL;
    }
    if (header)
        ring_copy_in(sock->recv_buf, sock->recv_capacity, sock->recv_tail,
                     &record, header);
    ring_copy_in(sock->recv_buf, sock->recv_capacity, sock->recv_tail + header,
                 data, amount);
    sock->recv_tail += header + amount;
    sock->read_sequence++;
    socket_recv_unlock(sock);
    return (int)amount;
}

static uint64_t socket_rcv_timeout_ms(long seconds, long microseconds,
                                      int nonblocking) {
    if (nonblocking) return 0;
    if (!seconds && !microseconds) return UINT64_MAX;
    if ((uint64_t)seconds > (UINT64_MAX - 1000) / 1000)
        return UINT64_MAX - 1;
    return (uint64_t)seconds * 1000 + ((uint64_t)microseconds + 999) / 1000;
}

static uint64_t socket_timeval_to_ticks(const struct timeval *tv) {
    uint64_t frequency;
    uint64_t ticks;
    uint64_t fraction;

    if (!tv->tv_sec && !tv->tv_usec) return UINT64_MAX;
    frequency = pit_freq ? pit_freq : 1000;
    fraction = ((uint64_t)tv->tv_usec * frequency + 999999) / 1000000;
    if (__builtin_mul_overflow((uint64_t)tv->tv_sec, frequency, &ticks) ||
        ticks >= (uint64_t)INT64_MAX - fraction) return INT64_MAX;
    return ticks + fraction;
}

static int socket_wait_for_data(socket_t **sock_ptr, int fd, int flags) {
    socket_t *sock;
    size_t used;
    uint64_t ready_generation;
    uint64_t wait_ticks;
    uint64_t deadline;
    int timed;
    int have_deadline;

    have_deadline = 0;
    deadline = 0;
    for (;;) {
        ready_generation = descriptor_ready_generation();
        spin_lock(&socket_table_lock);
        sock = get_socket(fd);
        if (!sock) {
            spin_unlock(&socket_table_lock);
            return -EBADF;
        }
        socket_recv_lock(sock);
        used = recv_buf_used(sock);
        socket_recv_unlock(sock);
        if (used != 0) {
            *sock_ptr = sock;
            return 1;
        }
        if (sock->peer_socket < 0 ||
            sock->peer_write_closed ||
            sock->shut_rd) {
            spin_unlock(&socket_table_lock);
            return 0;
        }
        if (sock->nonblocking || (flags & MSG_DONTWAIT)) {
            spin_unlock(&socket_table_lock);
            return -EAGAIN;
        }
        timed = sock->so_rcvtimeo.tv_sec || sock->so_rcvtimeo.tv_usec;
        if (timed && !have_deadline) {
            wait_ticks = socket_timeval_to_ticks(&sock->so_rcvtimeo);
            deadline = pit_get_ticks() + wait_ticks;
            have_deadline = 1;
        }
        if (timed) {
            wait_ticks = deadline - pit_get_ticks();
            if ((int64_t)wait_ticks <= 0) {
                spin_unlock(&socket_table_lock);
                return -EAGAIN;
            }
        } else {
            wait_ticks = UINT64_MAX;
        }
        spin_unlock(&socket_table_lock);
        descriptor_ready_wait(ready_generation, wait_ticks);
        if (task_has_pending_signals()) return -EINTR;
    }
}

static size_t recv_buf_read(socket_t *sock, void *data, size_t len, int flags,
                            socket_ancillary_t *ancillary) {
    size_t used;
    size_t amount;
    size_t header;
    size_t consumed;
    socket_record_t record;
    socket_rights_t *rights;
    socket_rights_t *copy;
    int i;

    socket_recv_lock(sock);
    used = recv_buf_used(sock);
    header = sock->type == SOCK_STREAM ? 0 : sizeof(record);
    if (!used || used < header || !sock->recv_buf) {
        socket_recv_unlock(sock);
        return 0;
    }
    record.length = used;
    record.timestamp = 0;
    if (header)
        ring_copy_out(&record, sock->recv_buf, sock->recv_capacity, sock->recv_head, header);
    rights = sock->rights_head;
    if (!header && rights) {
        if (rights->first > sock->receive_position)
            used = rights->first - sock->receive_position;
        else
            used = rights->end - sock->receive_position;
        if (record.length > used) record.length = used;
    }
    amount = len < record.length ? len : (size_t)record.length;
    consumed = header ? header + record.length : amount;
    if (ancillary) {
        ancillary->timestamp = sock->so_timestamp ? record.timestamp : 0;
        ancillary->record = header != 0;
    }
    if (rights && rights->first < sock->receive_position + consumed) {
        if (flags & MSG_PEEK) {
            if (ancillary) {
                copy = kmalloc(sizeof(*copy) + (size_t)rights->count * sizeof(task_fd_t));
                if (copy) {
                    copy->count = 0;
                    for (i = 0; i < rights->count; i++) {
                        if (socket_copy_pending_fd(&rights->entries[i], &copy->entries[i]) < 0)
                            break;
                        copy->count++;
                    }
                    ancillary->rights = copy;
                }
                ancillary->truncated = !copy || copy->count < rights->count;
            }
        } else {
            sock->rights_head = rights->next;
            if (!sock->rights_head) sock->rights_tail = NULL;
            if (ancillary) ancillary->rights = rights;
            else socket_free_rights_locked(rights);
        }
    }
    ring_copy_out(data, sock->recv_buf, sock->recv_capacity,
                  sock->recv_head + header, amount);
    if (!(flags & MSG_PEEK)) {
        sock->recv_head += consumed;
        sock->receive_position += consumed;
        socket_release_empty_recv_buffer(sock);
        if (!recv_buf_used(sock)) sock->receive_position = 0;
        sock->write_sequence++;
    }
    socket_recv_unlock(sock);
    if (header && (flags & MSG_TRUNC)) return (size_t)record.length;
    return amount;
}

static int sys_socket(int domain, const char *type_ptr, int protocol) {
    int type;
    int flags;
    int idx;
    int fd;
    int fd_flags;
    int locked;

    type = (int)(uintptr_t)type_ptr;
    flags = type & (SOCK_NONBLOCK | SOCK_CLOEXEC);
    type = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    
    if (domain != AF_INET && domain != AF_UNIX && domain != AF_INET6 && domain != 17) {
        return -EAFNOSUPPORT;
    }
#if !CONFIG_DRIVER_NET
    if (domain == AF_INET || domain == AF_INET6) {
        return -EAFNOSUPPORT;
    }
#endif
    if (domain == 17 && type != SOCK_RAW && type != SOCK_DGRAM) {
        return -ESOCKTNOSUPPORT;
    }
    
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_RAW && type != SOCK_SEQPACKET) {
        return -ESOCKTNOSUPPORT;
    }
    if (type == SOCK_RAW && (!current_task || !creds_has_capability(current_task, 13)))
        return -EPERM;
    if (domain == AF_UNIX && protocol) return -EPROTONOSUPPORT;
    if (domain == AF_INET || domain == AF_INET6) {
        if (type == SOCK_SEQPACKET) return -ESOCKTNOSUPPORT;
        if ((type == SOCK_STREAM && protocol && protocol != IPPROTO_TCP) ||
            (type == SOCK_DGRAM && protocol && protocol != IPPROTO_UDP))
            return -EPROTONOSUPPORT;
    }
    
    locked = task_fd_lock(current_task);
    spin_lock(&socket_table_lock);
    idx = alloc_socket();
    if (idx < 0) {
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return -EMFILE;
    }
    
    sockets[idx].domain = domain;
    sockets[idx].type = type;
    sockets[idx].protocol = protocol;
    sockets[idx].state = SOCKSTATE_CLOSED;
    sockets[idx].nonblocking = (flags & SOCK_NONBLOCK) ? 1 : 0;
    fd_flags = (flags & SOCK_CLOEXEC ? VFS_O_CLOEXEC : 0) |
               (flags & SOCK_NONBLOCK ? 0x800 : 0);
    fd = socket_fd_alloc(idx, fd_flags);
    if (fd < 0) {
        free_socket(idx, 0);
        socket_reclaim_storage();
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return fd;
    }
    spin_unlock(&socket_table_lock);
    task_fd_unlock(locked);
    return fd;
}

static int sys_socketpair(int domain, const char *type_ptr, int protocol,
                          int *sv) {
    int type;
    int flags;
    int sv_values[2];
    int idx1;
    int idx2;
    int fd_flags;
    int locked;

    if (protocol) return -EPROTONOSUPPORT;
    type = (int)(uintptr_t)type_ptr;
    flags = type & (SOCK_NONBLOCK | SOCK_CLOEXEC);
    type = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (!sv) return -EFAULT;

    if (domain != AF_UNIX) {
        return -EAFNOSUPPORT;
    }
    
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_SEQPACKET) {
        return -ESOCKTNOSUPPORT;
    }
    
    locked = task_fd_lock(current_task);
    spin_lock(&socket_table_lock);
    idx1 = alloc_socket();
    if (idx1 < 0) {
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return -EMFILE;
    }
    
    idx2 = alloc_socket();
    if (idx2 < 0) {
        free_socket(idx1, 0);
        socket_reclaim_storage();
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return -EMFILE;
    }
    
    sockets[idx1].domain = domain;
    sockets[idx1].type = type;
    sockets[idx1].state = SOCKSTATE_CONNECTED;
    sockets[idx1].nonblocking = (flags & SOCK_NONBLOCK) ? 1 : 0;
    sockets[idx1].peer_socket = idx2;
    sockets[idx1].peer_pid = current_task ? current_task->pid : 0;
    sockets[idx1].peer_uid = current_task ? current_task->euid : 0;
    sockets[idx1].peer_gid = current_task ? current_task->egid : 0;
    
    sockets[idx2].domain = domain;
    sockets[idx2].type = type;
    sockets[idx2].state = SOCKSTATE_CONNECTED;
    sockets[idx2].nonblocking = (flags & SOCK_NONBLOCK) ? 1 : 0;
    sockets[idx2].peer_socket = idx1;
    sockets[idx2].peer_pid = current_task ? current_task->pid : 0;
    sockets[idx2].peer_uid = current_task ? current_task->euid : 0;
    sockets[idx2].peer_gid = current_task ? current_task->egid : 0;
    
    fd_flags = (flags & SOCK_CLOEXEC ? VFS_O_CLOEXEC : 0) |
               (flags & SOCK_NONBLOCK ? 0x800 : 0);
    sv_values[0] = socket_fd_alloc(idx1, fd_flags);
    if (sv_values[0] < 0) {
        free_socket(idx1, 0);
        free_socket(idx2, 0);
        socket_reclaim_storage();
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return sv_values[0];
    }
    sv_values[1] = socket_fd_alloc(idx2, fd_flags);
    if (sv_values[1] < 0) {
        task_fd_free(current_task, sv_values[0]);
        socket_release_index(idx1, 0);
        free_socket(idx2, 0);
        socket_reclaim_storage();
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return sv_values[1];
    }
    if (copy_to_user(sv, sv_values, sizeof(sv_values)) < 0) {
        task_fd_free(current_task, sv_values[0]);
        task_fd_free(current_task, sv_values[1]);
        socket_release_index(idx1, 0);
        socket_release_index(idx2, 0);
        socket_reclaim_storage();
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return -EFAULT;
    }
    spin_unlock(&socket_table_lock);
    task_fd_unlock(locked);

    return 0;
}

static int socket_unix_path_matches(const socket_t *sock, const char *path,
                                    size_t abstract_length) {
    if (!sock->sun_path || sock->abstract_length != abstract_length) return 0;
    if (abstract_length) return memcmp(sock->sun_path, path, abstract_length) == 0;
    return strcmp(sock->sun_path, path) == 0;
}

static int find_unix_listener(const char *path, size_t abstract_length) {
    int i;
    for (i = 0; i < socket_capacity; i++) {
        if (sockets[i].in_use && sockets[i].domain == AF_UNIX &&
            sockets[i].state == SOCKSTATE_LISTENING &&
            socket_unix_path_matches(&sockets[i], path, abstract_length)) {
            return i;
        }
    }
    return -1;
}

static int socket_set_sun_path(socket_t *sock, const char *path,
                               size_t abstract_length) {
    size_t length;
    char *new_path;

    length = abstract_length;
    if (!length) {
        while (length < UNIX_PATH_MAX - 1 && path[length]) length++;
    }
    new_path = (char *)kmalloc(length + 1);
    if (!new_path) return -ENOMEM;
    memcpy(new_path, path, length);
    new_path[length] = '\0';
    kfree(sock->sun_path);
    sock->sun_path = new_path;
    sock->abstract_length = (uint8_t)abstract_length;
    return 0;
}



static int socket_create_path_node(const char *path) {
    char parent_path[UNIX_PATH_MAX];
    const char *name;
    const char *slash;
    size_t parent_length;
    vfs_node_t *existing;
    vfs_node_t *parent;
    int result;

    if (!path || path[0] != '/') return -EINVAL;
    existing = vfs_namei(path);
    if (existing) {
        vfs_release(existing);
        return -EADDRINUSE;
    }
    slash = strrchr(path, '/');
    if (!slash || !slash[1]) return -EINVAL;
    name = slash + 1;
    parent_length = (size_t)(slash - path);
    if (parent_length == 0) {
        parent_path[0] = '/';
        parent_path[1] = '\0';
    } else {
        if (parent_length >= sizeof(parent_path)) return -ENAMETOOLONG;
        memcpy(parent_path, path, parent_length);
        parent_path[parent_length] = '\0';
    }
    parent = vfs_namei(parent_path);
    if (!parent) return -ENOENT;
    result = vfs_get_mount_flags_for_node(parent) & VFS_MS_RDONLY ? -EROFS :
             vfs_check_perm(parent, VFS_PERM_WRITE | VFS_PERM_EXEC);
    if (result < 0) {
        vfs_release(parent);
        return result;
    }
    result = vfs_mknod(parent, name, S_IFSOCK | 0777);
    if (result < 0)
        result = vfs_create(parent, name, VFS_CREATE_SOCKET | 0777);
    vfs_release(parent);
    if (result < 0) return -EACCES;
    return 0;
}

static int socket_path_node_exists(const char *path) {
    vfs_node_t *node;
    int exists;

    node = vfs_namei(path);
    if (!node) return 0;
    exists = VFS_GET_TYPE(node->flags) == VFS_SOCKET;
    vfs_release(node);
    return exists;
}

static void socket_forget_unlinked_path(const char *path) {
    int i;

    if (socket_path_node_exists(path)) return;
    for (i = 0; i < socket_capacity; i++) {
        if (!sockets[i].in_use || !sockets[i].sun_path) continue;
        if (sockets[i].state != SOCKSTATE_BOUND &&
            sockets[i].state != SOCKSTATE_LISTENING) continue;
        if (!socket_unix_path_matches(&sockets[i], path, 0)) continue;
        kfree(sockets[i].sun_path);
        sockets[i].sun_path = NULL;
    }
}

static int socket_bind_udp(socket_t *sock, ipv4_addr_t addr4,
                           ipv6_addr_t addr6, uint32_t scope, uint16_t port) {
    int result;

    if (sock->domain == AF_INET6) {
        result = udp_socket_create6(addr6, scope, port, sock->so_rcvbuf,
                                    sock->ipv6_v6only, &sock->udp);
        if (result < 0) return result;
    } else {
        if (!ipv4_eq(addr4, IPV4_ZERO) && !netif_find_ipv4(addr4))
            return -EADDRNOTAVAIL;
        sock->udp = udp_socket_create(addr4, port, sock->so_rcvbuf);
        if (!sock->udp) return -EADDRINUSE;
        sock->local_addr = socket_addr_from_ipv4(addr4);
    }
    sock->local_port = sock->udp->local_port;
    sock->state = SOCKSTATE_BOUND;
    return 0;
}

static int sys_bind(int sockfd, const char *addr_ptr, int addrlen) {
    struct sockaddr_in *addr;
    struct sockaddr_in6 *addr6;
    struct sockaddr_un *uaddr;
    ipv6_addr_t ip6;
    socket_addr_copy_t sa;
    socket_t *sock;
    int path_result;
    int result;
    int i;
    size_t abstract_length;

    result = socket_copy_addr(&sa, addr_ptr, addrlen);
    if (result < 0) return result;
    spin_lock(&socket_table_lock);
    sock = get_socket(sockfd);
    if (!sock) {
        result = -EBADF;
        goto out;
    }
    
    if (sock->state != SOCKSTATE_CLOSED || sock->udp) {
        result = -EINVAL;
        goto out;
    }
    
    if (sock->domain == AF_UNIX) {
        uaddr = addr_ptr ? &sa.u.un : NULL;
        if (!uaddr || addrlen < 3) {
            result = -EINVAL;
            goto out;
        }
        if (uaddr->sun_family != AF_UNIX) {
            result = -EAFNOSUPPORT;
            goto out;
        }
        if (uaddr->sun_path[0] == '\0') {
            abstract_length = (size_t)addrlen - offsetof(struct sockaddr_un, sun_path);
            if (abstract_length > sizeof(uaddr->sun_path)) {
                result = -EINVAL;
                goto out;
            }
            for (i = 0; i < socket_capacity; i++) {
                if (!sockets[i].in_use || sockets[i].domain != AF_UNIX ||
                    (sockets[i].state != SOCKSTATE_BOUND &&
                     sockets[i].state != SOCKSTATE_LISTENING)) continue;
                if (socket_unix_path_matches(&sockets[i], uaddr->sun_path,
                                              abstract_length)) {
                    result = -EADDRINUSE;
                    goto out;
                }
            }
            result = socket_set_sun_path(sock, uaddr->sun_path, abstract_length);
            if (!result) sock->state = SOCKSTATE_BOUND;
            goto out;
        }
        socket_forget_unlinked_path(uaddr->sun_path);
        if (socket_set_sun_path(sock, uaddr->sun_path, 0) < 0) {
            result = -ENOMEM;
            goto out;
        }
        path_result = socket_create_path_node(sock->sun_path);
        if (path_result < 0) {
            kfree(sock->sun_path);
            sock->sun_path = NULL;
            result = path_result;
            goto out;
        }
        sock->state = SOCKSTATE_BOUND;
        goto out;
    }
    
    if (sock->domain == AF_INET6) {
        addr6 = addr_ptr ? &sa.u.in6 : NULL;
        if (!addr6 || addrlen < (int)sizeof(struct sockaddr_in6)) {
            result = -EINVAL;
            goto out;
        }
        if (addr6->sin6_family != AF_INET6) {
            result = -EAFNOSUPPORT;
            goto out;
        }
        if (sock->type != SOCK_DGRAM) {
            result = -EOPNOTSUPP;
            goto out;
        }
        memcpy(&ip6, addr6->sin6_addr.s6_addr, sizeof(ip6));
        result = socket_bind_udp(sock, IPV4_ZERO, ip6, addr6->sin6_scope_id,
                                 ntohs(addr6->sin6_port));
        goto out;
    }

    addr = addr_ptr ? &sa.u.in : NULL;
    if (!addr || addrlen < (int)sizeof(struct sockaddr_in)) {
        result = -EINVAL;
        goto out;
    }
    
    if (sock->domain == AF_INET && addr->sin_family != AF_INET) {
        result = -EAFNOSUPPORT;
        goto out;
    }
    
    if (sock->type == SOCK_DGRAM) {
        result = socket_bind_udp(sock, socket_ipv4_from_addr(addr->sin_addr.s_addr),
                                 (ipv6_addr_t){{0}}, 0, ntohs(addr->sin_port));
        goto out;
    }
    sock->local_addr = addr->sin_addr.s_addr;
    sock->local_port = ntohs(addr->sin_port);
    if (!sock->local_port) sock->local_port = alloc_ephemeral_port();

    sock->state = SOCKSTATE_BOUND;
out:
    spin_unlock(&socket_table_lock);
    return result;
}

static int sys_connect(int sockfd, const char *addr_ptr, int addrlen) {
    struct sockaddr_in *addr;
    struct sockaddr_in6 *addr6;
    struct sockaddr_un *uaddr;
    int listener_idx;
    int peer_idx;
    int socket_idx;
    int i;
    socket_t *sock;
    task_t *listener_task;
    tcp_socket_t *tcp;
    uint16_t remote_port;
    pid_t listener_pid;
    socket_addr_copy_t sa;
    const char *upath;
    vfs_node_t *node;
    uint32_t mapped_addr;
    ipv6_addr_t peer_ip6;
    size_t n;
    size_t capacity;
    size_t ncap;
    pending_conn_t *nb;

    i = socket_copy_addr(&sa, addr_ptr, addrlen);
    if (i < 0) return i;
    spin_lock(&socket_table_lock);
    sock = get_socket(sockfd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    socket_idx = socket_fd_index(current_task, sockfd);
    
    if ((sock->domain == AF_INET || sock->domain == AF_INET6) &&
        sock->type == SOCK_DGRAM &&
        addr_ptr && addrlen >= (int)sizeof(uint16_t) && sa.u.in.sin_family == AF_UNSPEC) {
        sock->state = sock->udp ? SOCKSTATE_BOUND : SOCKSTATE_CLOSED;
        sock->remote_addr = 0;
        sock->remote_port = 0;
        sock->remote_scope = 0;
        memset(&sock->remote_ip6, 0, sizeof(sock->remote_ip6));
        udp_socket_set_peer(sock->udp, (ipv6_addr_t){{0}}, 0, 0);
        spin_unlock(&socket_table_lock);
        return 0;
    }
    if (sock->state == SOCKSTATE_CONNECTING) {
        if (sock->tcp && sock->tcp->state == TCP_STATE_ESTABLISHED) {
            sock->state = SOCKSTATE_CONNECTED;
            spin_unlock(&socket_table_lock);
            return 0;
        }
        spin_unlock(&socket_table_lock);
        return -EALREADY;
    }
    if (sock->state == SOCKSTATE_CONNECTED &&
        !((sock->domain == AF_INET || sock->domain == AF_INET6) && sock->type == SOCK_DGRAM)) {
        spin_unlock(&socket_table_lock);
        return -EISCONN;
    }
    
    if (sock->state == SOCKSTATE_LISTENING) {
        spin_unlock(&socket_table_lock);
        return -EINVAL;
    }
    
    if (sock->domain == AF_UNIX) {
        uaddr = addr_ptr ? &sa.u.un : NULL;
        if (!uaddr || addrlen < 3) {
            spin_unlock(&socket_table_lock);
            return -EINVAL;
        }
        if (uaddr->sun_family != AF_UNIX) {
            spin_unlock(&socket_table_lock);
            return -EAFNOSUPPORT;
        }
        spin_unlock(&socket_table_lock);
        upath = uaddr->sun_path;
        n = 0;
        if (!upath[0]) {
            n = (size_t)addrlen - offsetof(struct sockaddr_un, sun_path);
            if (n > sizeof(uaddr->sun_path)) return -EINVAL;
        } else {
            node = vfs_namei(upath);
            if (!node || VFS_GET_TYPE(node->flags) != VFS_SOCKET) {
                vfs_release(node);
                return -ECONNREFUSED;
            }
            i = vfs_check_perm(node, VFS_PERM_WRITE);
            vfs_release(node);
            if (i < 0) return i;
        }
        spin_lock(&socket_table_lock);
        sock = get_socket(sockfd);
        if (!sock || sock->state == SOCKSTATE_CONNECTED ||
            sock->state == SOCKSTATE_LISTENING) {
            spin_unlock(&socket_table_lock);
            return -ECONNREFUSED;
        }
        listener_idx = find_unix_listener(upath, n);
        if (listener_idx < 0) {
            spin_unlock(&socket_table_lock);
            return -ECONNREFUSED;
        }
        if (sock->type != sockets[listener_idx].type) {
            spin_unlock(&socket_table_lock);
            return -EPROTOTYPE;
        }

        if (sockets[listener_idx].backlog_count >= sockets[listener_idx].backlog_size) {
            spin_unlock(&socket_table_lock);
            return -EAGAIN;
        }
        if (sockets[listener_idx].backlog_count >= sockets[listener_idx].backlog_capacity) {
            capacity = (size_t)sockets[listener_idx].backlog_capacity;
            ncap = capacity ? capacity * 2 : BACKLOG_INIT_SIZE;
            if (ncap > (size_t)sockets[listener_idx].backlog_size)
                ncap = (size_t)sockets[listener_idx].backlog_size;
            nb = (pending_conn_t *)krealloc(sockets[listener_idx].backlog,
                                            ncap * sizeof(pending_conn_t));
            if (!nb) {
                spin_unlock(&socket_table_lock);
                return -ECONNREFUSED;
            }
            memset(nb + capacity, 0, (ncap - capacity) * sizeof(*nb));
            sockets[listener_idx].backlog = nb;
            sockets[listener_idx].backlog_capacity = (int)ncap;
        }
        
        peer_idx = alloc_socket();
        if (peer_idx < 0) {
            spin_unlock(&socket_table_lock);
            return -ENOMEM;
        }
        sock = &sockets[socket_idx];
        
        sockets[peer_idx].domain = AF_UNIX;
        sockets[peer_idx].type = sockets[listener_idx].type;
        sockets[peer_idx].owner_pid = sockets[listener_idx].owner_pid;
        sockets[peer_idx].state = SOCKSTATE_CONNECTED;
        sockets[peer_idx].peer_socket = socket_idx;
        sockets[peer_idx].peer_pid = sock->owner_pid;
        sockets[peer_idx].peer_uid = current_task ? current_task->euid : 0;
        sockets[peer_idx].peer_gid = current_task ? current_task->egid : 0;
        if (socket_set_sun_path(&sockets[peer_idx], upath, n) < 0) {
            free_socket(peer_idx, 0);
            socket_reclaim_storage();
            spin_unlock(&socket_table_lock);
            return -ENOMEM;
        }
        
        for (i = 0; i < sockets[listener_idx].backlog_capacity; i++) {
            if (!sockets[listener_idx].backlog[i].valid) {
                sockets[listener_idx].backlog[i].valid = 1;
                sockets[listener_idx].backlog[i].peer_idx = peer_idx;
                sockets[listener_idx].backlog_count++;
                break;
            }
        }
        
        sock->peer_socket = peer_idx;
        listener_pid = sockets[listener_idx].owner_pid;
        sock->peer_pid = listener_pid;
        sock->state = SOCKSTATE_CONNECTED;
        spin_unlock(&socket_table_lock);
        listener_task = task_find_retain(listener_pid);
        spin_lock(&socket_table_lock);
        sock = get_socket(sockfd);
        if (sock && sock->peer_socket == peer_idx) {
            sock->peer_uid = listener_task ? listener_task->euid : 0;
            sock->peer_gid = listener_task ? listener_task->egid : 0;
        }
        spin_unlock(&socket_table_lock);
        task_release_ref(listener_task);
        descriptor_ready_notify();
        return 0;
    }
    if (sock->domain == AF_INET6) {
        addr6 = addr_ptr ? &sa.u.in6 : NULL;
        if (!addr6 || addrlen < (int)sizeof(struct sockaddr_in6)) {
            spin_unlock(&socket_table_lock);
            return -EINVAL;
        }
        if (addr6->sin6_family != AF_INET6) {
            spin_unlock(&socket_table_lock);
            return -EAFNOSUPPORT;
        }
        memcpy(&peer_ip6, addr6->sin6_addr.s6_addr, sizeof(peer_ip6));
        if (sock->type == SOCK_DGRAM) {
            if (!addr6->sin6_port ||
                (addr6->sin6_scope_id && !netif_find_index(addr6->sin6_scope_id))) {
                spin_unlock(&socket_table_lock);
                return addr6->sin6_port ? -ENODEV : -EINVAL;
            }
            if (!sock->udp) {
                i = socket_bind_udp(sock, IPV4_ZERO, (ipv6_addr_t){{0}}, 0, 0);
                if (i < 0) {
                    spin_unlock(&socket_table_lock);
                    return i;
                }
            }
            if ((ipv6_is_mapped(peer_ip6) && !sock->udp->ipv4_enabled) ||
                (!ipv6_is_mapped(peer_ip6) && !sock->udp->ipv6_enabled)) {
                spin_unlock(&socket_table_lock);
                return -EAFNOSUPPORT;
            }
            sock->remote_ip6 = peer_ip6;
            sock->remote_scope = addr6->sin6_scope_id;
            sock->remote_port = ntohs(addr6->sin6_port);
            udp_socket_set_peer(sock->udp, peer_ip6, sock->remote_scope, sock->remote_port);
            sock->state = SOCKSTATE_CONNECTED;
            spin_unlock(&socket_table_lock);
            return 0;
        }
        if (!ipv6_is_mapped(peer_ip6) || sock->ipv6_v6only) {
            spin_unlock(&socket_table_lock);
            return -EOPNOTSUPP;
        }
        memcpy(&mapped_addr, peer_ip6.octets + 12, sizeof(mapped_addr));
        sa.u.in.sin_addr.s_addr = mapped_addr;
        sock->remote_ip6 = peer_ip6;
    }

    addr = addr_ptr ? &sa.u.in : NULL;
    if (!addr || addrlen < (int)sizeof(struct sockaddr_in)) {
        spin_unlock(&socket_table_lock);
        return -EINVAL;
    }
    
    if (sock->domain == AF_INET && addr->sin_family != AF_INET) {
        spin_unlock(&socket_table_lock);
        return -EAFNOSUPPORT;
    }
    
    sock->remote_addr = addr->sin_addr.s_addr;
    sock->remote_port = ntohs(addr->sin_port);
    
    if (sock->state == SOCKSTATE_CLOSED && sock->type != SOCK_DGRAM) {
        sock->local_port = alloc_ephemeral_port();
    }
    if (sock->type == SOCK_DGRAM) {
        if (!sock->remote_port) {
            spin_unlock(&socket_table_lock);
            return -EINVAL;
        }
        if (!sock->udp) {
            i = socket_bind_udp(sock, IPV4_ZERO, (ipv6_addr_t){{0}}, 0, 0);
            if (i < 0) {
                spin_unlock(&socket_table_lock);
                return i;
            }
        }
        udp_socket_set_peer(sock->udp,
            ipv4_mapped_address(socket_ipv4_from_addr(sock->remote_addr)), 0,
            sock->remote_port);
        sock->state = SOCKSTATE_CONNECTED;
        spin_unlock(&socket_table_lock);
        return 0;
    }

    sock->tcp = tcp_socket_create();
    if (!sock->tcp) {
        spin_unlock(&socket_table_lock);
        return -ENOMEM;
    }
    sock->tcp->ttl = (uint8_t)sock->ip_ttl;
    sock->tcp->keepalive = (uint8_t)(sock->so_keepalive ? 1 : 0);
    sock->tcp->cork = (uint8_t)(sock->tcp_cork ? 1 : 0);
    sock->tcp->fastopen = (uint8_t)(sock->tcp_fastopen ? 1 : 0);
    sock->tcp->user_timeout = (uint64_t)sock->tcp_user_timeout;

    if (sock->nonblocking) {
        tcp = sock->tcp;
        remote_port = sock->remote_port;
        spin_unlock(&socket_table_lock);
        if (tcp_connect_start(tcp,
                              socket_ipv4_from_addr(addr->sin_addr.s_addr),
                              remote_port) < 0) {
            spin_lock(&socket_table_lock);
            sock = get_socket(sockfd);
            if (sock && sock->tcp == tcp) {
                sock->tcp = NULL;
                sock->state = SOCKSTATE_CLOSED;
            }
            spin_unlock(&socket_table_lock);
            tcp_socket_close(tcp);
            return -ECONNREFUSED;
        }
        spin_lock(&socket_table_lock);
        sock = get_socket(sockfd);
        if (!sock || sock->tcp != tcp) {
            spin_unlock(&socket_table_lock);
            tcp_socket_close(tcp);
            return -EBADF;
        }
        sock->local_port = tcp->local_port;
        sock->local_addr = socket_addr_from_ipv4(tcp->local_ip);
        sock->state = SOCKSTATE_CONNECTING;
        spin_unlock(&socket_table_lock);
        return -EINPROGRESS;
    }

    tcp = sock->tcp;
    remote_port = sock->remote_port;
    spin_unlock(&socket_table_lock);
    if (tcp_connect(tcp, socket_ipv4_from_addr(addr->sin_addr.s_addr),
                    remote_port, 60000) < 0) {
        spin_lock(&socket_table_lock);
        sock = get_socket(sockfd);
        if (sock && sock->tcp == tcp) {
            sock->tcp = NULL;
            sock->state = SOCKSTATE_CLOSED;
        }
        spin_unlock(&socket_table_lock);
        tcp_socket_close(tcp);
        return -ECONNREFUSED;
    }

    spin_lock(&socket_table_lock);
    sock = get_socket(sockfd);
    if (!sock || sock->tcp != tcp) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    sock->local_port = tcp->local_port;
    sock->local_addr = socket_addr_from_ipv4(tcp->local_ip);
    sock->state = SOCKSTATE_CONNECTED;
    spin_unlock(&socket_table_lock);
    return 0;
}

static int sys_listen(int sockfd, const char *backlog_ptr, int unused) {
    int backlog;
    socket_t *sock;

    (void)unused;
    backlog = (int)(uintptr_t)backlog_ptr;
    if (backlog < 1) backlog = 1;
    if ((size_t)backlog > SIZE_MAX / sizeof(pending_conn_t)) return -ENOMEM;

    spin_lock(&socket_table_lock);
    sock = get_socket(sockfd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    if (sock->state == SOCKSTATE_LISTENING) {
        if (sock->domain == AF_INET && sock->type == SOCK_STREAM &&
            tcp_update_listen(sock->local_port, backlog) < 0) {
            spin_unlock(&socket_table_lock);
            return -EINVAL;
        }
        sock->backlog_size = backlog;
        spin_unlock(&socket_table_lock);
        return 0;
    }
    if (sock->state != SOCKSTATE_BOUND) {
        spin_unlock(&socket_table_lock);
        return -EINVAL;
    }
    if (sock->type != SOCK_STREAM && sock->type != SOCK_SEQPACKET) {
        spin_unlock(&socket_table_lock);
        return -EOPNOTSUPP;
    }
    kfree(sock->backlog);
    sock->backlog = NULL;
    sock->backlog_capacity = 0;

    sock->backlog_size = backlog;
    sock->backlog_count = 0;
    sock->state = SOCKSTATE_LISTENING;
    if (sock->domain == AF_INET && sock->type == SOCK_STREAM) {
        if (tcp_listen(sock->local_port, backlog) < 0) {
            sock->state = SOCKSTATE_BOUND;
            spin_unlock(&socket_table_lock);
            return -EADDRINUSE;
        }
    }
    spin_unlock(&socket_table_lock);
    descriptor_ready_notify();
    return 0;
}

int socket_close_fd(int fd);

static int socket_put_accept_addr(const char *addr_ptr, uint64_t addrlen_ptr,
                                   const void *addr, socklen_t size) {
    socklen_t len;

    if (!addr_ptr) return 0;
    if (!addrlen_ptr ||
        copy_from_user(&len, (const void *)(uintptr_t)addrlen_ptr,
                       sizeof(len)) < 0) return -EFAULT;
    if (copy_to_user((void *)(uintptr_t)addr_ptr, addr,
                     len < size ? len : size) < 0) return -EFAULT;
    return copy_to_user((void *)(uintptr_t)addrlen_ptr, &size, sizeof(size)) < 0 ?
           -EFAULT : 0;
}

static int sys_accept4(int sockfd, const char *addr_ptr,
                       uint64_t addrlen_ptr, int flags) {
    int idx;
    int i;
    int listener_idx;
    int conn_idx;
    int accepted_fd;
    int fd_flags;
    int locked;
    int nonblocking;
    uint64_t start;
    uint64_t elapsed;
    uint64_t timeout;
    struct sockaddr_in addr;
    uint16_t family;
    pending_conn_t *conn;
    socket_t *sock;
    tcp_socket_t *accepted_tcp;
    uint64_t ready_generation;
    uint16_t remote_port;
    uint32_t remote_addr;
    int result;

    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    fd_flags = flags & (SOCK_NONBLOCK | SOCK_CLOEXEC);
    nonblocking = (flags & SOCK_NONBLOCK) != 0;
    start = pit_get_ticks();
    listener_idx = -1;
    accepted_tcp = NULL;
    for (;;) {
        ready_generation = descriptor_ready_generation();
        locked = task_fd_lock(current_task);
        spin_lock(&socket_table_lock);
        sock = get_socket(sockfd);
        if (!sock) {
            spin_unlock(&socket_table_lock);
            task_fd_unlock(locked);
            return -EBADF;
        }
        listener_idx = socket_fd_index(current_task, sockfd);
        if (sock->state != SOCKSTATE_LISTENING) {
            spin_unlock(&socket_table_lock);
            task_fd_unlock(locked);
            return -EINVAL;
        }
        if (sock->domain == AF_INET && sock->type == SOCK_STREAM) {
            if (!accepted_tcp)
                accepted_tcp = tcp_accept(sock->local_port);
            if (accepted_tcp) break;
        } else if (sock->backlog_count != 0) {
            break;
        }
        timeout = socket_timeval_to_ticks(&sock->so_rcvtimeo);
        elapsed = pit_get_ticks() - start;
        if (sock->nonblocking || (timeout != UINT64_MAX && elapsed >= timeout)) {
            spin_unlock(&socket_table_lock);
            task_fd_unlock(locked);
            return -EAGAIN;
        }
        family = sock->domain;
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        if (family == AF_INET) netif_poll_all();
        descriptor_ready_wait(ready_generation,
            timeout == UINT64_MAX ? UINT64_MAX : timeout - elapsed);
        if (task_has_pending_signals()) return -EINTR;
    }

    if (sock->domain == AF_UNIX) {
        conn = NULL;
        for (i = 0; i < sock->backlog_capacity; i++) {
            if (sock->backlog[i].valid) {
                conn = &sock->backlog[i];
                break;
            }
        }
        if (!conn) {
            spin_unlock(&socket_table_lock);
            task_fd_unlock(locked);
            return -EAGAIN;
        }
        
        idx = conn->peer_idx;
        accepted_fd = socket_fd_alloc(idx, fd_flags);
        if (accepted_fd < 0) {
            spin_unlock(&socket_table_lock);
            task_fd_unlock(locked);
            return accepted_fd;
        }
        sockets[idx].nonblocking = nonblocking;
        conn->valid = 0;
        sock->backlog_count--;
        spin_unlock(&socket_table_lock);
        family = AF_UNIX;
        result = socket_put_accept_addr(addr_ptr, addrlen_ptr, &family,
                                        sizeof(family));
        if (result < 0) socket_close_fd(accepted_fd);
        task_fd_unlock(locked);
        return result < 0 ? result : accepted_fd;
    }
    
    if (sock->domain == AF_INET && sock->type == SOCK_STREAM) {
        if (!accepted_tcp) {
            spin_unlock(&socket_table_lock);
            task_fd_unlock(locked);
            return -EAGAIN;
        }
        idx = alloc_socket();
        if (idx < 0) {
            tcp_socket_close(accepted_tcp);
            spin_unlock(&socket_table_lock);
            task_fd_unlock(locked);
            return -EMFILE;
        }
        sock = &sockets[listener_idx];

        sockets[idx].domain = sock->domain;
        sockets[idx].type = sock->type;
        sockets[idx].protocol = sock->protocol;
        sockets[idx].state = SOCKSTATE_CONNECTED;
        sockets[idx].local_addr = sock->local_addr;
        sockets[idx].local_port = sock->local_port;
        sockets[idx].remote_addr =
            socket_addr_from_ipv4(accepted_tcp->remote_ip);
        sockets[idx].remote_port = accepted_tcp->remote_port;
        sockets[idx].nonblocking = nonblocking;
        sockets[idx].tcp = accepted_tcp;
        accepted_tcp->ttl = (uint8_t)sock->ip_ttl;
        accepted_tcp->keepalive = sock->so_keepalive ? 1 : 0;
        accepted_fd = socket_fd_alloc(idx, fd_flags);
        if (accepted_fd < 0) {
            sockets[idx].tcp = NULL;
            tcp_socket_close(accepted_tcp);
            free_socket(idx, 0);
            socket_reclaim_storage();
            spin_unlock(&socket_table_lock);
            task_fd_unlock(locked);
            return accepted_fd;
        }

        remote_port = sockets[idx].remote_port;
        remote_addr = sockets[idx].remote_addr;
        spin_unlock(&socket_table_lock);

        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(remote_port);
        addr.sin_addr.s_addr = remote_addr;
        result = socket_put_accept_addr(addr_ptr, addrlen_ptr, &addr, sizeof(addr));
        if (result < 0) socket_close_fd(accepted_fd);
        task_fd_unlock(locked);
        return result < 0 ? result : accepted_fd;
    }

    conn = NULL;
    conn_idx = -1;
    for (i = 0; i < sock->backlog_capacity; i++) {
        if (sock->backlog[i].valid) {
            conn = &sock->backlog[i];
            conn_idx = i;
            break;
        }
    }
    
    if (!conn) {
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return -EAGAIN;
    }
    
    idx = alloc_socket();
    if (idx < 0) {
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return -EMFILE;
    }
    sock = &sockets[listener_idx];
    conn = &sock->backlog[conn_idx];

    sockets[idx].domain = sock->domain;
    sockets[idx].type = sock->type;
    sockets[idx].protocol = sock->protocol;
    sockets[idx].state = SOCKSTATE_CONNECTED;
    sockets[idx].local_addr = sock->local_addr;
    sockets[idx].local_port = sock->local_port;
    sockets[idx].remote_addr = conn->remote_addr;
    sockets[idx].remote_port = conn->remote_port;
    sockets[idx].nonblocking = nonblocking;
    accepted_fd = socket_fd_alloc(idx, fd_flags);
    if (accepted_fd < 0) {
        free_socket(idx, 0);
        socket_reclaim_storage();
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return accepted_fd;
    }
    
    conn->valid = 0;
    sock->backlog_count--;
    remote_port = sockets[idx].remote_port;
    remote_addr = sockets[idx].remote_addr;
    spin_unlock(&socket_table_lock);

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(remote_port);
    addr.sin_addr.s_addr = remote_addr;
    result = socket_put_accept_addr(addr_ptr, addrlen_ptr, &addr, sizeof(addr));
    if (result < 0) socket_close_fd(accepted_fd);
    task_fd_unlock(locked);
    return result < 0 ? result : accepted_fd;
}

static int sys_accept(int sockfd, const char *addr_ptr, uint64_t addrlen_ptr) {
    return sys_accept4(sockfd, addr_ptr, addrlen_ptr, 0);
}

static int sys_getsockopt(int sockfd, const char *level_ptr, int optname,
                          uint64_t optval_ptr, uint64_t optlen_ptr,
                          int unused) {
    union {
        int value;
        struct ucred credentials;
        struct timeval tv;
        struct linger linger;
    } option;
    socklen_t capacity;
    socklen_t size;
    void *optval;
    socklen_t *optlen;
    socket_t *sock;
    int level;
    int supported;

    (void)unused;
    level = (int)(uintptr_t)level_ptr;
    optval = (void *)(uintptr_t)optval_ptr;
    optlen = (socklen_t *)(uintptr_t)optlen_ptr;
    if (copy_from_user(&capacity, optlen, sizeof(capacity)) < 0) return -EFAULT;

    spin_lock(&socket_table_lock);
    sock = get_socket(sockfd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    size = sizeof(option.value);
    supported = 1;
    if (level == IPPROTO_TCP && optname == TCP_NODELAY)
        option.value = sock->tcp_nodelay;
    else if (level == IPPROTO_IP && optname == IP_TTL)
        option.value = sock->ip_ttl;
    else if (level == IPPROTO_IPV6 && optname == IPV6_V6ONLY)
        option.value = sock->ipv6_v6only;
    else if (level == SOL_SOCKET) {
        switch (optname) {
            case SO_RCVTIMEO:
            case SO_SNDTIMEO:
                option.tv = optname == SO_RCVTIMEO ? sock->so_rcvtimeo : sock->so_sndtimeo;
                size = sizeof(option.tv);
                break;
            case SO_LINGER:
                option.linger = sock->so_linger;
                size = sizeof(option.linger);
                break;
            case SO_PEERCRED:
                option.credentials.pid = sock->peer_pid;
                option.credentials.uid = sock->peer_uid;
                option.credentials.gid = sock->peer_gid;
                size = sizeof(option.credentials);
                break;
            case SO_TYPE:
                option.value = sock->type;
                break;
            case SO_ACCEPTCONN:
                option.value = sock->state == SOCKSTATE_LISTENING;
                break;
            case SO_DOMAIN:
                option.value = sock->domain;
                break;
            case SO_PROTOCOL:
                option.value = sock->protocol;
                if (!option.value && (sock->domain == AF_INET || sock->domain == AF_INET6))
                    option.value = sock->type == SOCK_STREAM ? IPPROTO_TCP :
                                   sock->type == SOCK_DGRAM ? IPPROTO_UDP : 0;
                break;
            case SO_ERROR:
                option.value = sock->error;
                if (capacity >= size) sock->error = 0;
                break;
            case SO_REUSEADDR:
                option.value = sock->so_reuseaddr;
                break;
            case SO_REUSEPORT:
                option.value = sock->so_reuseport;
                break;
            case SO_KEEPALIVE:
                option.value = sock->so_keepalive;
                break;
            case SO_BROADCAST:
                option.value = sock->so_broadcast;
                break;
            case SO_SNDBUF:
                option.value = sock->so_sndbuf;
                break;
            case SO_RCVBUF:
                option.value = sock->so_rcvbuf;
                break;
            case SO_PASSCRED:
                option.value = sock->so_passcred;
                break;
            case SO_TIMESTAMP:
                option.value = sock->so_timestamp;
                break;
            default:
                supported = 0;
                break;
        }
    } else {
        supported = 0;
    }
    spin_unlock(&socket_table_lock);
    if (!supported) return -ENOPROTOOPT;
    if (capacity < size) return -EINVAL;
    if (copy_to_user(optval, &option, size) < 0 ||
        copy_to_user(optlen, &size, sizeof(size)) < 0)
        return -EFAULT;
    return 0;
}

static int sys_setsockopt(int sockfd, const char *level_ptr, int optname,
                          uint64_t optval_ptr, int optlen, int unused) {
    int level;
    int value;
    void *optval;
    struct timeval tv;
    struct linger linger;
    socket_t *sock;
    (void)unused;

    level = (int)(uintptr_t)level_ptr;
    optval = (void *)(uintptr_t)optval_ptr;
    if (!optval) return -EINVAL;

    if (level == IPPROTO_TCP && (optname == TCP_NODELAY || optname == TCP_CORK ||
                                 optname == TCP_FASTOPEN || optname == TCP_USER_TIMEOUT)) {
        if (optlen < (int)sizeof(int)) return -EINVAL;
        if (copy_from_user(&value, optval, sizeof(value)) < 0)
            return -EFAULT;
        spin_lock(&socket_table_lock);
        sock = get_socket(sockfd);
        if (!sock) {
            spin_unlock(&socket_table_lock);
            return -EBADF;
        }
        if (optname == TCP_NODELAY) sock->tcp_nodelay = value ? 1 : 0;
        else if (optname == TCP_CORK) {
            sock->tcp_cork = value ? 1 : 0;
            if (sock->tcp) sock->tcp->cork = value ? 1 : 0;
        } else if (optname == TCP_FASTOPEN) {
            sock->tcp_fastopen = value ? 1 : 0;
            if (sock->tcp) sock->tcp->fastopen = value ? 1 : 0;
        } else {
            if (value < 0) value = 0;
            sock->tcp_user_timeout = value;
            if (sock->tcp) sock->tcp->user_timeout = (uint64_t)value;
        }
        spin_unlock(&socket_table_lock);
        return 0;
    }
    if (level == IPPROTO_IP && (optname == IP_ADD_MEMBERSHIP || optname == IP_DROP_MEMBERSHIP)) {
        struct in_addr maddr;
        udp_mcast_t *mc;
        udp_mcast_t **pp;
        uint8_t *b;
        if (optlen < (int)sizeof(maddr)) return -EINVAL;
        if (copy_from_user(&maddr, optval, sizeof(maddr)) < 0) return -EFAULT;
        spin_lock(&socket_table_lock);
        sock = get_socket(sockfd);
        if (!sock || (sock->domain != AF_INET && sock->domain != AF_INET6)) {
            spin_unlock(&socket_table_lock);
            return -EBADF;
        }
        b = (uint8_t *)&maddr.s_addr;
        if (optname == IP_ADD_MEMBERSHIP) {
            for (mc = sock->ip_mcast; mc; mc = mc->next) {
                if (mc->group.octets[0] == b[0] &&
                    mc->group.octets[1] == b[1] &&
                    mc->group.octets[2] == b[2] &&
                    mc->group.octets[3] == b[3]) break;
            }
            if (!mc) {
                mc = (udp_mcast_t *)kmalloc(sizeof(udp_mcast_t));
                if (!mc) { spin_unlock(&socket_table_lock); return -ENOMEM; }
                mc->group.octets[0] = b[0];
                mc->group.octets[1] = b[1];
                mc->group.octets[2] = b[2];
                mc->group.octets[3] = b[3];
                mc->next = sock->ip_mcast;
                sock->ip_mcast = mc;
            }
        } else {
            pp = &sock->ip_mcast;
            while (*pp) {
                if ((*pp)->group.octets[0] == b[0] &&
                    (*pp)->group.octets[1] == b[1] &&
                    (*pp)->group.octets[2] == b[2] &&
                    (*pp)->group.octets[3] == b[3]) {
                    udp_mcast_t *dead = *pp;
                    *pp = dead->next;
                    kfree(dead);
                    break;
                }
                pp = &(*pp)->next;
            }
        }
        spin_unlock(&socket_table_lock);
        return 0;
    }
    if (level == IPPROTO_IP && optname == IP_TTL) {
        if (optlen < (int)sizeof(int)) return -EINVAL;
        if (copy_from_user(&value, optval, sizeof(value)) < 0)
            return -EFAULT;
        if (value < 1 || value > 255) return -EINVAL;
        spin_lock(&socket_table_lock);
        sock = get_socket(sockfd);
        if (!sock) {
            spin_unlock(&socket_table_lock);
            return -EBADF;
        }
        sock->ip_ttl = value;
        if (sock->tcp) sock->tcp->ttl = (uint8_t)value;
        if (sock->udp) sock->udp->ttl = (uint8_t)value;
        spin_unlock(&socket_table_lock);
        return 0;
    }
    if (level == IPPROTO_IPV6 && optname == IPV6_V6ONLY) {
        if (optlen < (int)sizeof(int)) return -EINVAL;
        if (copy_from_user(&value, optval, sizeof(value)) < 0)
            return -EFAULT;
        spin_lock(&socket_table_lock);
        sock = get_socket(sockfd);
        if (!sock) {
            spin_unlock(&socket_table_lock);
            return -EBADF;
        }
        if (sock->domain != AF_INET6 || sock->state != SOCKSTATE_CLOSED || sock->udp) {
            spin_unlock(&socket_table_lock);
            return -EINVAL;
        }
        sock->ipv6_v6only = value ? 1 : 0;
        spin_unlock(&socket_table_lock);
        return 0;
    }
    if (level != SOL_SOCKET) return -ENOPROTOOPT;
    if (optname == SO_RCVTIMEO || optname == SO_SNDTIMEO) {
        if (optlen < (int)sizeof(tv)) return -EINVAL;
        if (copy_from_user(&tv, optval, sizeof(tv)) < 0) return -EFAULT;
        if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000)
            return -EINVAL;
        spin_lock(&socket_table_lock);
        sock = get_socket(sockfd);
        if (!sock) {
            spin_unlock(&socket_table_lock);
            return -EBADF;
        }
        if (optname == SO_RCVTIMEO) sock->so_rcvtimeo = tv;
        else sock->so_sndtimeo = tv;
        spin_unlock(&socket_table_lock);
        return 0;
    }
    if (optname == SO_LINGER) {
        if (optlen < (int)sizeof(linger)) return -EINVAL;
        if (copy_from_user(&linger, optval, sizeof(linger)) < 0)
            return -EFAULT;
        if (linger.l_onoff < 0 || linger.l_linger < 0) return -EINVAL;
        spin_lock(&socket_table_lock);
        sock = get_socket(sockfd);
        if (!sock) {
            spin_unlock(&socket_table_lock);
            return -EBADF;
        }
        sock->so_linger = linger;
        spin_unlock(&socket_table_lock);
        return 0;
    }
    if (optlen < (int)sizeof(int)) return -EINVAL;
    if (copy_from_user(&value, optval, sizeof(value)) < 0) return -EFAULT;

    spin_lock(&socket_table_lock);
    sock = get_socket(sockfd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    switch (optname) {
        case SO_REUSEADDR:
            sock->so_reuseaddr = value ? 1 : 0;
            break;
        case SO_REUSEPORT:
            sock->so_reuseport = value ? 1 : 0;
            break;
        case SO_KEEPALIVE:
            sock->so_keepalive = value ? 1 : 0;
            if (sock->tcp) sock->tcp->keepalive = value ? 1 : 0;
            break;
        case SO_BROADCAST:
            sock->so_broadcast = value ? 1 : 0;
            break;
        case SO_SNDBUF:
            if (value <= 0) {
                spin_unlock(&socket_table_lock);
                return -EINVAL;
            }
            sock->so_sndbuf = value;
            break;
        case SO_RCVBUF:
            if (value <= 0) {
                spin_unlock(&socket_table_lock);
                return -EINVAL;
            }
            socket_recv_lock(sock);
            sock->so_rcvbuf = value;
            if (sock->udp)
                __atomic_store_n(&sock->udp->recv_limit, (size_t)value, __ATOMIC_RELAXED);
            socket_recv_unlock(sock);
            break;
        case SO_PASSCRED:
            sock->so_passcred = value ? 1 : 0;
            break;
        case SO_TIMESTAMP:
            sock->so_timestamp = value ? 1 : 0;
            break;
        default:
            spin_unlock(&socket_table_lock);
            return -ENOPROTOOPT;
    }

    spin_unlock(&socket_table_lock);
    return 0;
}

static int sys_getsockname(int sockfd, const char *addr_ptr,
                           uint64_t addrlen_ptr) {
    socket_t *sock;
    const socklen_t *ulen;
    socklen_t alen;
    int domain;
    uint16_t local_port;
    uint32_t local_addr;
    ipv6_addr_t address6;
    uint32_t scope;
    char kpath[UNIX_PATH_MAX];
    size_t pathlen;
    struct sockaddr_in kaddr;
    struct sockaddr_in6 kaddr6;
    struct sockaddr_un kunix;
    socklen_t need;
    size_t copy;

    if (!addr_ptr || !addrlen_ptr) return -EINVAL;
    ulen = (const socklen_t *)(uintptr_t)addrlen_ptr;
    if (copy_from_user(&alen, ulen, sizeof(alen)) != 0) return -EFAULT;

    spin_lock(&socket_table_lock);
    sock = get_socket(sockfd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    domain = sock->domain;
    local_port = sock->local_port;
    local_addr = sock->local_addr;
    address6 = (ipv6_addr_t){{0}};
    scope = 0;
    if (domain == AF_INET6) {
        if (sock->udp) {
            address6 = sock->udp->local_ip6;
            scope = sock->udp->local_scope;
        } else if (sock->tcp) {
            address6 = ipv4_mapped_address(socket_ipv4_from_addr(local_addr));
        }
    }
    pathlen = 0;
    if (domain == AF_UNIX && sock->sun_path) {
        pathlen = sock->abstract_length ? sock->abstract_length :
                  strlen(sock->sun_path) + 1;
        memcpy(kpath, sock->sun_path, pathlen);
    }
    spin_unlock(&socket_table_lock);

    if (domain == AF_UNIX) {
        need = (socklen_t)(sizeof(uint16_t) + pathlen);
        memset(&kunix, 0, sizeof(kunix));
        kunix.sun_family = AF_UNIX;
        if (pathlen) memcpy(kunix.sun_path, kpath, pathlen);
        copy = alen < need ? alen : need;
        if (copy_to_user((void *)(uintptr_t)addr_ptr, &kunix, copy) != 0)
            return -EFAULT;
        if (copy_to_user((void *)(uintptr_t)addrlen_ptr, &need, sizeof(need)) != 0)
            return -EFAULT;
        return 0;
    }

    if (domain == AF_INET6) {
        memset(&kaddr6, 0, sizeof(kaddr6));
        kaddr6.sin6_family = AF_INET6;
        kaddr6.sin6_port = htons(local_port);
        kaddr6.sin6_scope_id = scope;
        memcpy(kaddr6.sin6_addr.s6_addr, &address6, sizeof(address6));
        need = sizeof(kaddr6);
        if (copy_to_user((void *)(uintptr_t)addr_ptr, &kaddr6,
                         alen < need ? alen : need) != 0) return -EFAULT;
        if (copy_to_user((void *)(uintptr_t)addrlen_ptr, &need, sizeof(need)) != 0)
            return -EFAULT;
        return 0;
    }

    if (alen < sizeof(kaddr)) return -EINVAL;
    memset(&kaddr, 0, sizeof(kaddr));
    kaddr.sin_family = AF_INET;
    kaddr.sin_port = htons(local_port);
    kaddr.sin_addr.s_addr = local_addr;
    if (copy_to_user((void *)(uintptr_t)addr_ptr, &kaddr, sizeof(kaddr)) != 0)
        return -EFAULT;
    need = sizeof(kaddr);
    if (copy_to_user((void *)(uintptr_t)addrlen_ptr, &need, sizeof(need)) != 0)
        return -EFAULT;
    return 0;
}

static int sys_getpeername(int sockfd, const char *addr_ptr,
                           uint64_t addrlen_ptr) {
    socket_t *sock;
    const socklen_t *ulen;
    socklen_t alen;
    int domain;
    int connected;
    uint16_t remote_port;
    uint32_t remote_addr;
    ipv6_addr_t address6;
    uint32_t scope;
    struct sockaddr_in kaddr;
    struct sockaddr_in6 kaddr6;
    struct sockaddr_un kunix;
    socklen_t need;

    if (!addr_ptr || !addrlen_ptr) return -EINVAL;
    ulen = (const socklen_t *)(uintptr_t)addrlen_ptr;
    if (copy_from_user(&alen, ulen, sizeof(alen)) != 0) return -EFAULT;

    spin_lock(&socket_table_lock);
    sock = get_socket(sockfd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    connected = sock->state == SOCKSTATE_CONNECTED;
    domain = sock->domain;
    remote_port = sock->remote_port;
    remote_addr = sock->remote_addr;
    address6 = sock->tcp ? ipv4_mapped_address(socket_ipv4_from_addr(remote_addr)) :
               sock->remote_ip6;
    scope = sock->remote_scope;
    spin_unlock(&socket_table_lock);

    if (!connected) return -ENOTCONN;

    if (domain == AF_UNIX) {
        if (alen < sizeof(uint16_t)) return -EINVAL;
        memset(&kunix, 0, sizeof(kunix));
        kunix.sun_family = AF_UNIX;
        need = sizeof(uint16_t);
        if (copy_to_user((void *)(uintptr_t)addr_ptr, &kunix, need) != 0)
            return -EFAULT;
        if (copy_to_user((void *)(uintptr_t)addrlen_ptr, &need, sizeof(need)) != 0)
            return -EFAULT;
        return 0;
    }

    if (domain == AF_INET6) {
        memset(&kaddr6, 0, sizeof(kaddr6));
        kaddr6.sin6_family = AF_INET6;
        kaddr6.sin6_port = htons(remote_port);
        kaddr6.sin6_scope_id = scope;
        memcpy(kaddr6.sin6_addr.s6_addr, &address6, sizeof(address6));
        need = sizeof(kaddr6);
        if (copy_to_user((void *)(uintptr_t)addr_ptr, &kaddr6,
                         alen < need ? alen : need) != 0) return -EFAULT;
        if (copy_to_user((void *)(uintptr_t)addrlen_ptr, &need, sizeof(need)) != 0)
            return -EFAULT;
        return 0;
    }

    if (alen < sizeof(kaddr)) return -EINVAL;
    memset(&kaddr, 0, sizeof(kaddr));
    kaddr.sin_family = AF_INET;
    kaddr.sin_port = htons(remote_port);
    kaddr.sin_addr.s_addr = remote_addr;
    if (copy_to_user((void *)(uintptr_t)addr_ptr, &kaddr, sizeof(kaddr)) != 0)
        return -EFAULT;
    need = sizeof(kaddr);
    if (copy_to_user((void *)(uintptr_t)addrlen_ptr, &need, sizeof(need)) != 0)
        return -EFAULT;
    return 0;
}

static int socket_send_buffer(int sockfd, const char *buf_ptr, int len,
                               int flags, uint64_t dest_addr_ptr, int addrlen,
                               int kernel_buffer, socket_rights_t **rights,
                               const task_fd_t *entry) {
    const void *buf;
    int ret;
    int total;
    socket_t *sock;
    int held __attribute__((cleanup(socket_drop_operation))) = -1;
    int index;
    socket_t *peer;
    struct sockaddr_in destination;
    struct sockaddr_in6 destination6;
    ipv6_addr_t dest6;
    uint32_t scope;
    uint32_t destination_addr;
    ipv4_addr_t dest_ip;
    uint16_t destination_port;
    int domain;
    int type;
    int state;
    int peer_idx;
    int nonblocking;
    int allow_broadcast;
    uint64_t generation;
    uint64_t timeout_ticks;
    uint64_t start;
    uint64_t elapsed;
    uint32_t remote_addr;
    uint16_t remote_port;
    tcp_socket_t *tcp;
    udp_socket_t *udp;

    if (len < 0) return -EINVAL;
    if (!kernel_buffer && len > 0 && !user_access_ok(buf_ptr, (size_t)len, UACCESS_READ))
        return -EFAULT;
    start = pit_get_ticks();
    total = 0;

retry:
    generation = descriptor_ready_generation();
    spin_lock(&socket_table_lock);
    if (held >= 0) {
        sock = &sockets[held];
    } else if (entry) {
        index = socket_descriptor_index(entry);
        sock = index >= 0 && index < socket_capacity && sockets[index].in_use ?
               &sockets[index] : NULL;
    } else {
        sock = get_socket(sockfd);
    }
    if (!sock) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    if (sock->type == SOCK_STREAM && sock->state != SOCKSTATE_CONNECTED) {
        if (sock->state == SOCKSTATE_CONNECTING) {
            spin_unlock(&socket_table_lock);
            return -EAGAIN;
        }
        spin_unlock(&socket_table_lock);
        return -ENOTCONN;
    }
    if (sock->shut_wr) {
        spin_unlock(&socket_table_lock);
        return total ? total : -EPIPE;
    }
    buf = (const void *)(uintptr_t)buf_ptr;
    nonblocking = sock->nonblocking || (flags & MSG_DONTWAIT);
    timeout_ticks = socket_timeval_to_ticks(&sock->so_sndtimeo);
    if (sock->domain == AF_UNIX) {
        peer_idx = sock->peer_socket;
        if (peer_idx < 0 || peer_idx >= socket_capacity ||
            !(peer = &sockets[peer_idx])->in_use || peer->shut_rd) {
            spin_unlock(&socket_table_lock);
            return total ? total : -EPIPE;
        }
        if (!len && sock->type == SOCK_STREAM) {
            spin_unlock(&socket_table_lock);
            return 0;
        }
        if (sock->type != SOCK_STREAM &&
            (uint64_t)len + sizeof(socket_record_t) > (size_t)peer->so_rcvbuf) {
            spin_unlock(&socket_table_lock);
            return -EMSGSIZE;
        }
        if (held < 0) {
            held = (int)(sock - sockets);
            sock->descriptor_refs++;
        }
        ret = recv_buf_write(peer, len ? (const uint8_t *)buf + total : buf,
                             (size_t)(len - total), rights);
        spin_unlock(&socket_table_lock);
        if (ret > 0 || (!len && ret == 0)) {
            total += ret;
            descriptor_ready_notify_key(SOCKET_KEY(peer_idx));
            if (total == len || nonblocking) return total;
        }
        if (ret < 0 && ret != -EAGAIN) return total ? total : ret;
        elapsed = pit_get_ticks() - start;
        if (nonblocking || (timeout_ticks != UINT64_MAX && elapsed >= timeout_ticks))
            return total ? total : -EAGAIN;
        if (!kernel_buffer) user_access_end();
        descriptor_ready_wait_borrowed_keys(generation,
            timeout_ticks == UINT64_MAX ? UINT64_MAX : timeout_ticks - elapsed,
            NULL, 0);
        if (!kernel_buffer) user_access_begin();
        if (task_has_pending_signals()) return total ? total : -EINTR;
        goto retry;
    }
    domain = sock->domain;
    type = sock->type;
    state = sock->state;
    remote_addr = sock->remote_addr;
    remote_port = sock->remote_port;
    if ((domain == AF_INET || domain == AF_INET6) && type == SOCK_DGRAM && !sock->udp) {
        ret = socket_bind_udp(sock, IPV4_ZERO, (ipv6_addr_t){{0}}, 0, 0);
        if (ret < 0) {
            spin_unlock(&socket_table_lock);
            return ret;
        }
    }
    dest6 = sock->remote_ip6;
    scope = sock->remote_scope;
    allow_broadcast = sock->so_broadcast;
    tcp = sock->tcp;
    udp = sock->udp;
    if (udp) udp->ttl = (uint8_t)sock->ip_ttl;
    if (tcp || udp) {
        held = (int)(sock - sockets);
        sock->descriptor_refs++;
    }
    spin_unlock(&socket_table_lock);

    if (domain == AF_INET6 && type == SOCK_DGRAM) {
        destination_port = remote_port;
        if (dest_addr_ptr) {
            if (addrlen < (int)sizeof(destination6)) return -EINVAL;
            if (copy_from_user(&destination6, (void *)(uintptr_t)dest_addr_ptr,
                               sizeof(destination6)) < 0) return -EFAULT;
            if (destination6.sin6_family != AF_INET6) return -EAFNOSUPPORT;
            memcpy(&dest6, destination6.sin6_addr.s6_addr, sizeof(dest6));
            destination_port = ntohs(destination6.sin6_port);
            scope = destination6.sin6_scope_id;
        } else if (state != SOCKSTATE_CONNECTED) {
            return -EDESTADDRREQ;
        }
        if (!destination_port) return -EINVAL;
        if (!allow_broadcast && ipv6_is_mapped(dest6) &&
            ipv4_is_broadcast(udp->netif, ipv6_mapped_address(dest6)))
            return -EACCES;
        ret = udp_socket_send6(udp, dest6, scope, destination_port, (uint8_t *)buf,
                               (uint64_t)len);
        return ret < 0 ? ret : len;
    }

    if (domain == AF_INET && type == SOCK_DGRAM) {
        if (dest_addr_ptr) {
            if (addrlen < (int)sizeof(destination) ||
                copy_from_user(&destination,
                    (const void *)(uintptr_t)dest_addr_ptr,
                    sizeof(destination)) < 0)
                return -EFAULT;
            if (destination.sin_family != AF_INET) return -EAFNOSUPPORT;
            destination_addr = destination.sin_addr.s_addr;
            destination_port = ntohs(destination.sin_port);
        } else {
            if (state != SOCKSTATE_CONNECTED) return -EDESTADDRREQ;
            destination_addr = remote_addr;
            destination_port = remote_port;
        }
        if (!destination_port) return -EINVAL;
        dest_ip = socket_ipv4_from_addr(destination_addr);
        if (!allow_broadcast && ipv4_is_broadcast(udp->netif, dest_ip))
            return -EACCES;
        ret = udp_socket_send(udp, dest_ip,
                              destination_port, (uint8_t *)buf,
                              (uint64_t)len);
        return ret == -EMSGSIZE ? ret : ret < 0 ? -EIO : len;
    }

    if (domain == AF_INET && type == SOCK_STREAM && tcp) {
        return tcp_send_mode(tcp, (uint8_t *)buf, (uint64_t)len, nonblocking,
                             timeout_ticks);
    }
    
    return -EOPNOTSUPP;
}

static int sys_sendto(int sockfd, const char *buffer, int length,
                      int flags, uint64_t address, int address_length) {
    int ret;

    user_access_begin();
    ret = socket_send_buffer(sockfd, buffer, length, flags, address,
                             address_length, 0, NULL, NULL);
    user_access_end();
    if (ret == -EPIPE && !(flags & MSG_NOSIGNAL))
        deliver_signal_to_task(current_task, 13);
    return ret;
}

static int socket_send_vectors(int sockfd, const struct iovec *iovecs,
                               int iovcnt, int flags, uint64_t address,
                               int address_length, size_t *bytes, socket_rights_t **rights) {
    struct iovec iov;
    size_t total;
    size_t offset;
    uint8_t *buffer;
    int result;
    int iov_index;

    total = 0;
    for (iov_index = 0; iov_index < iovcnt; iov_index++) {
        if (copy_from_user(&iov, &iovecs[iov_index], sizeof(iov)) < 0)
            return -EFAULT;
        if (iov.iov_len > INT32_MAX - total) return -EMSGSIZE;
        if (!user_access_ok(iov.iov_base, iov.iov_len, UACCESS_READ))
            return -EFAULT;
        total += iov.iov_len;
    }
    if (bytes) *bytes = total;
    if (iovcnt == 1 && (!rights || !*rights))
        return sys_sendto(sockfd, iov.iov_base, (int)total, flags,
                           address,
                           address_length);
    buffer = total ? kmalloc(total) : NULL;
    if (total && !buffer) return -ENOMEM;
    offset = 0;
    for (iov_index = 0; iov_index < iovcnt; iov_index++) {
        if (copy_from_user(&iov, &iovecs[iov_index], sizeof(iov)) < 0 ||
            iov.iov_len > total - offset ||
            (iov.iov_len && copy_from_user(buffer + offset, iov.iov_base,
                                           iov.iov_len) < 0)) {
            kfree(buffer);
            return -EFAULT;
        }
        offset += iov.iov_len;
    }
    result = socket_send_buffer(sockfd, (const char *)buffer, (int)offset,
                                 flags, address,
                                 address_length, 1, rights, NULL);
    kfree(buffer);
    if (result == -EPIPE && !(flags & MSG_NOSIGNAL))
        deliver_signal_to_task(current_task, 13);
    return result;
}

static int socket_sendmsg(int sockfd, const char *msg_ptr, int flags, size_t *bytes) {
    struct msghdr msg;
    struct cmsghdr cmsg;
    socket_rights_t *rights __attribute__((cleanup(socket_free_rights))) = NULL;
    int rights_result;

    if (!is_socket_fd(sockfd)) return -EBADF;
    if (!msg_ptr || copy_from_user(&msg, msg_ptr, sizeof(msg)) < 0)
        return -EFAULT;
    if (msg.msg_iovlen < 0) return -EINVAL;
    if (msg.msg_iovlen != 0 && !msg.msg_iov) return -EFAULT;
    if (msg.msg_iovlen > 0 &&
        ((uint64_t)(uintptr_t)msg.msg_iov > UINT64_MAX -
         (uint64_t)msg.msg_iovlen * sizeof(struct iovec) ||
         !user_access_ok(msg.msg_iov,
                         (uint64_t)msg.msg_iovlen * sizeof(struct iovec),
                         UACCESS_READ)))
        return -EFAULT;

    if (msg.msg_control && msg.msg_controllen >= sizeof(struct cmsghdr)) {
        if (copy_from_user(&cmsg, msg.msg_control, sizeof(cmsg)) < 0)
            return -EFAULT;
        if (cmsg.cmsg_level == SOL_SOCKET && cmsg.cmsg_type == SCM_RIGHTS) {
            rights_result = socket_collect_rights(sockfd, &msg, &cmsg, &rights);
            if (rights_result < 0) return rights_result;
        }
    }

    return socket_send_vectors(sockfd, msg.msg_iov, msg.msg_iovlen, flags,
                               (uint64_t)(uintptr_t)msg.msg_name, msg.msg_namelen, bytes, &rights);
}

int socket_write_vectors(int fd, const void *iov, int count) {
    return socket_send_vectors(fd, iov, count, 0, 0, 0, NULL, NULL);
}

static int sys_sendmsg(int sockfd, const char *msg_ptr, int flags) {
    return socket_sendmsg(sockfd, msg_ptr, flags, NULL);
}

static int sys_sendmmsg(int fd, uint64_t messages, unsigned int count, int flags) {
    struct mmsghdr *message;
    unsigned int sent;
    unsigned int length;
    size_t bytes;
    int result;

    if (!count) return 0;
    if (count > INT32_MAX) return -EINVAL;
    result = 0;
    for (sent = 0; sent < count; sent++, messages += sizeof(*message)) {
        if (messages >= KERNEL_VMA || KERNEL_VMA - messages < sizeof(*message)) {
            result = -EFAULT;
            break;
        }
        message = (struct mmsghdr *)(uintptr_t)messages;
        result = socket_sendmsg(fd, (const char *)&message->msg_hdr, flags, &bytes);
        if (result < 0) break;
        length = (unsigned int)result;
        if (copy_to_user(&message->msg_len, &length, sizeof(length)) < 0) {
            result = -EFAULT;
            break;
        }
        if (length < bytes) return (int)sent + 1;
    }
    return sent ? (int)sent : result;
}

static int socket_receive_buffer(int sockfd, const char *buf_ptr, int len,
                                  int flags, uint64_t src_addr_ptr,
                                  uint64_t addrlen_ptr, int kernel_buffer,
                                  socket_ancillary_t *ancillary) {
    void *buf;
    uint64_t timeout_ms;
    uint64_t full_dgram;
    int ret;
    int total;
    int wait_result;
    socket_t *sock;
    int held __attribute__((cleanup(socket_drop_operation))) = -1;
    ipv4_addr_t source_ip;
    uint16_t source_port;
    struct sockaddr_in source;
    struct sockaddr_in6 source6;
    ipv6_addr_t source_ip6;
    uint32_t source_scope;
    socklen_t source_length;
    int domain;
    int type;
    int nonblocking;
    int timestamp_enabled;
    int shut_rd;
    int state;
    long timeout_sec;
    long timeout_usec;
    tcp_socket_t *tcp;
    udp_socket_t *udp;
    uint64_t key;

    if (len < 0) return -EINVAL;
    if (!kernel_buffer && len > 0 && !user_access_ok(buf_ptr, (size_t)len, UACCESS_WRITE))
        return -EFAULT;
    
    buf = (void *)(uintptr_t)buf_ptr;
    spin_lock(&socket_table_lock);
    sock = get_socket(sockfd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    domain = sock->domain;
    type = sock->type;
    nonblocking = sock->nonblocking;
    timestamp_enabled = sock->so_timestamp;
    shut_rd = sock->shut_rd;
    state = sock->state;
    timeout_sec = sock->so_rcvtimeo.tv_sec;
    timeout_usec = sock->so_rcvtimeo.tv_usec;
    if ((domain == AF_INET || domain == AF_INET6) && type == SOCK_DGRAM && !sock->udp) {
        ret = socket_bind_udp(sock, IPV4_ZERO, (ipv6_addr_t){{0}}, 0, 0);
        if (ret < 0) {
            spin_unlock(&socket_table_lock);
            return ret;
        }
    }
    tcp = sock->tcp;
    udp = sock->udp;
    if (tcp || udp) {
        held = (int)(sock - sockets);
        sock->descriptor_refs++;
    }
    spin_unlock(&socket_table_lock);

    if (type == SOCK_STREAM && !len) return 0;
    if (type == SOCK_STREAM && state != SOCKSTATE_CONNECTED) return -ENOTCONN;
    if (shut_rd) return 0;

    if (domain == AF_INET6 && type == SOCK_DGRAM) {
        timeout_ms = nonblocking || (flags & MSG_DONTWAIT) ? 0 :
            timeout_sec || timeout_usec ? socket_rcv_timeout_ms(timeout_sec, timeout_usec, 0) :
            UINT64_MAX;
        ret = udp_socket_recv6(udp, buf, (uint64_t)len, &source_ip6, &source_scope,
                               &source_port, timeout_ms, (flags & MSG_PEEK) != 0,
                               &full_dgram, timestamp_enabled && ancillary ?
                               &ancillary->timestamp : NULL);
        if (ret < 0) return ret;
        if (src_addr_ptr && addrlen_ptr) {
            if (copy_from_user(&source_length, (void *)(uintptr_t)addrlen_ptr,
                               sizeof(source_length)) < 0) return -EFAULT;
            memset(&source6, 0, sizeof(source6));
            source6.sin6_family = AF_INET6;
            source6.sin6_port = htons(source_port);
            memcpy(source6.sin6_addr.s6_addr, &source_ip6, sizeof(source_ip6));
            if (source_ip6.octets[0] == 0xfe && (source_ip6.octets[1] & 0xc0) == 0x80)
                source6.sin6_scope_id = source_scope;
            if (copy_to_user((void *)(uintptr_t)src_addr_ptr, &source6,
                source_length < sizeof(source6) ? source_length : sizeof(source6)) < 0)
                return -EFAULT;
            source_length = sizeof(source6);
            if (copy_to_user((void *)(uintptr_t)addrlen_ptr, &source_length,
                             sizeof(source_length)) < 0) return -EFAULT;
        }
        return flags & MSG_TRUNC ? (int)full_dgram : ret;
    }

    if (domain == AF_INET && type == SOCK_DGRAM) {
        if (nonblocking || (flags & MSG_DONTWAIT))
            timeout_ms = 0;
        else if (timeout_sec || timeout_usec)
            timeout_ms = socket_rcv_timeout_ms(timeout_sec, timeout_usec, 0);
        else
            timeout_ms = UINT64_MAX;
        ret = udp_socket_recv6(udp, buf, (uint64_t)len, &source_ip6, NULL,
                               &source_port, timeout_ms, (flags & MSG_PEEK) != 0,
                               &full_dgram, timestamp_enabled && ancillary ?
                               &ancillary->timestamp : NULL);
        if (ret >= 0) source_ip = ipv6_mapped_address(source_ip6);
        if (ret < 0) return ret;
        if ((flags & MSG_TRUNC) && full_dgram > (uint64_t)ret)
            ret = (int)full_dgram;
        if (src_addr_ptr && addrlen_ptr) {
            if (copy_from_user(&source_length,
                    (const void *)(uintptr_t)addrlen_ptr,
                    sizeof(source_length)) < 0)
                return -EFAULT;
            memset(&source, 0, sizeof(source));
            source.sin_family = AF_INET;
            source.sin_port = htons(source_port);
            source.sin_addr.s_addr = socket_addr_from_ipv4(source_ip);
            if (copy_to_user((void *)(uintptr_t)src_addr_ptr, &source,
                             source_length < sizeof(source) ?
                             source_length : sizeof(source)) < 0)
                return -EFAULT;
            source_length = sizeof(source);
            if (copy_to_user((void *)(uintptr_t)addrlen_ptr,
                             &source_length, sizeof(source_length)) < 0)
                return -EFAULT;
        }
        return ret;
    }

    if (domain == AF_INET && type == SOCK_STREAM && tcp) {
        if (shut_rd || len == 0) return 0;
        nonblocking = nonblocking || (flags & MSG_DONTWAIT);
        timeout_ms = socket_rcv_timeout_ms(timeout_sec, timeout_usec, nonblocking);
        if ((flags & MSG_WAITALL) && !nonblocking && !(flags & MSG_PEEK)) {
            total = 0;
            while (total < len) {
                ret = tcp_recv(tcp, (uint8_t *)buf + total,
                               (uint64_t)(len - total), timeout_ms, 0);
                if (ret <= 0) {
                    if (total) return total;
                    if (ret < 0) return ret;
                    return tcp_receive_closed(tcp) ? 0 : -EAGAIN;
                }
                total += ret;
            }
            return total;
        }
        ret = tcp_recv(tcp, (uint8_t *)buf, (uint64_t)len, timeout_ms,
                       (flags & MSG_PEEK) != 0);
        return ret == 0 && !tcp_receive_closed(tcp) ? -EAGAIN : ret;
    }

    wait_result = socket_wait_for_data(&sock, sockfd, flags);
    if (wait_result <= 0) return wait_result;
    if ((flags & MSG_WAITALL) && !(flags & MSG_DONTWAIT) &&
        sock->type == SOCK_STREAM) {
        total = 0;
        for (;;) {
            ret = (int)recv_buf_read(sock, (uint8_t *)buf + total,
                                     (size_t)(len - total),
                                     flags, ancillary);
            if (ret > 0) {
                if (flags & MSG_PEEK) {
                    spin_unlock(&socket_table_lock);
                    return ret;
                }
                total += ret;
                if (total >= len || (ancillary && ancillary->rights)) break;
            } else if (total > 0) {
                break;
            }
            key = socket_read_key(sock);
            spin_unlock(&socket_table_lock);
            if (total > 0) descriptor_ready_notify_key(key);
            wait_result = socket_wait_for_data(&sock, sockfd, flags);
            if (wait_result <= 0) return total > 0 ? total : wait_result;
        }
        key = socket_read_key(sock);
        spin_unlock(&socket_table_lock);
        if (total > 0) descriptor_ready_notify_key(key);
        return total;
    }
    ret = (int)recv_buf_read(sock, buf, len, flags, ancillary);
    key = socket_read_key(sock);
    spin_unlock(&socket_table_lock);
    if ((ret > 0 || type != SOCK_STREAM) && !(flags & MSG_PEEK))
        descriptor_ready_notify_key(key);
    return ret;
}

static int sys_recvfrom(int sockfd, const char *buffer, int length,
                        int flags, uint64_t address, uint64_t address_length) {
    int ret;

    user_access_begin();
    ret = socket_receive_buffer(sockfd, buffer, length, flags, address,
                                address_length, 0, NULL);
    user_access_end();
    return ret;
}

static int sys_recvmsg(int sockfd, const char *msg_ptr, int flags) {
    struct msghdr msg;
    struct cmsghdr cmsg;
    struct iovec iov;
    size_t total;
    size_t offset;
    size_t amount;
    size_t copied;
    uint8_t *buffer;
    int recvd;
    int allocated;
    socket_t *sock;
    struct ucred credentials;
    int is_dgram;
    socklen_t user_controllen;
    socklen_t cred_len;
    int nfds;
    socklen_t needed;
    int *out_fds;
    int i;
    int newfd;
    int locked;
    int iov_index;
    uint8_t *control_data;
    size_t control_used;
    int delivered;
    int control_error;
    int pass_credentials;
    int seqpacket;
    struct timeval timestamp;
    socket_ancillary_t ancillary __attribute__((cleanup(socket_free_ancillary))) = {0};

    if (!is_socket_fd(sockfd)) return -EBADF;
    if (!msg_ptr || copy_from_user(&msg, msg_ptr, sizeof(msg)) < 0)
        return -EFAULT;
    if (msg.msg_iovlen < 0) return -EINVAL;
    if (msg.msg_iovlen != 0 && !msg.msg_iov) return -EFAULT;
    if (msg.msg_iovlen > 0 &&
        ((uint64_t)(uintptr_t)msg.msg_iov > UINT64_MAX -
         (uint64_t)msg.msg_iovlen * sizeof(struct iovec) ||
         !user_access_ok(msg.msg_iov,
                         (uint64_t)msg.msg_iovlen * sizeof(struct iovec),
                         UACCESS_READ)))
        return -EFAULT;

    msg.msg_flags = 0;
    user_controllen = msg.msg_controllen;

    locked = task_fd_lock(current_task);
    spin_lock(&socket_table_lock);
    sock = get_socket(sockfd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return -EBADF;
    }
    is_dgram = sock->type != SOCK_STREAM;
    memset(&credentials, 0, sizeof(credentials));
    pass_credentials = sock->so_passcred && sock->domain == AF_UNIX;
    if (pass_credentials) {
        credentials.pid = sock->peer_pid;
        credentials.uid = sock->peer_uid;
        credentials.gid = sock->peer_gid;
    }
    seqpacket = sock->type == SOCK_SEQPACKET;
    spin_unlock(&socket_table_lock);
    task_fd_unlock(locked);

    total = 0;
    for (iov_index = 0; iov_index < msg.msg_iovlen; iov_index++) {
        if (copy_from_user(&iov, &msg.msg_iov[iov_index], sizeof(iov)) < 0)
            return -EFAULT;
        if (iov.iov_len > INT32_MAX - total) return -EMSGSIZE;
        if (!user_access_ok(iov.iov_base, iov.iov_len, UACCESS_WRITE))
            return -EFAULT;
        total += iov.iov_len;
    }
    allocated = msg.msg_iovlen != 1;
    buffer = allocated ? (total ? kmalloc(total) : NULL) : iov.iov_base;
    if (allocated && total && !buffer) return -ENOMEM;
    user_access_begin();
    recvd = socket_receive_buffer(sockfd, (const char *)buffer, (int)total,
                                   flags | (is_dgram ? MSG_TRUNC : 0),
                                   (uint64_t)(uintptr_t)msg.msg_name,
                                   msg.msg_name ? (uint64_t)(uintptr_t)
                                       &((struct msghdr *)msg_ptr)->msg_namelen : 0,
                                   allocated, &ancillary);
    user_access_end();
    if (recvd < 0) {
        if (allocated) kfree(buffer);
        return recvd;
    }
    copied = (size_t)recvd < total ? (size_t)recvd : total;
    if ((size_t)recvd > total) msg.msg_flags |= MSG_TRUNC;
    offset = 0;
    for (iov_index = 0; allocated && iov_index < msg.msg_iovlen && offset < copied;
         iov_index++) {
        if (copy_from_user(&iov, &msg.msg_iov[iov_index], sizeof(iov)) < 0) {
            if (allocated) kfree(buffer);
            return -EFAULT;
        }
        amount = copied - offset;
        if (amount > iov.iov_len) amount = iov.iov_len;
        if (copy_to_user(iov.iov_base, buffer + offset, amount) < 0) {
            if (allocated) kfree(buffer);
            return -EFAULT;
        }
        offset += amount;
    }
    if (allocated) kfree(buffer);
    if (msg.msg_name && copy_from_user(&msg.msg_namelen,
            &((struct msghdr *)msg_ptr)->msg_namelen,
            sizeof(msg.msg_namelen)) < 0) return -EFAULT;
    msg.msg_controllen = 0;
    if (seqpacket && ancillary.record) msg.msg_flags |= MSG_EOR;
    if (ancillary.truncated) msg.msg_flags |= MSG_CTRUNC;
    if (pass_credentials || ancillary.timestamp) {
        control_used = 0;
        for (i = 0; i < 2; i++) {
            if ((i == 0 && !pass_credentials) || (i == 1 && !ancillary.timestamp))
                continue;
            cred_len = sizeof(cmsg) + (i == 0 ? sizeof(credentials) : sizeof(timestamp));
            if (!msg.msg_control || control_used > user_controllen ||
                cred_len > user_controllen - control_used) {
                msg.msg_flags |= MSG_CTRUNC;
                continue;
            }
            memset(&cmsg, 0, sizeof(cmsg));
            cmsg.cmsg_len = cred_len;
            cmsg.cmsg_level = SOL_SOCKET;
            cmsg.cmsg_type = i == 0 ? SCM_CREDENTIALS : SO_TIMESTAMP;
            control_data = (uint8_t *)msg.msg_control + control_used;
            timestamp.tv_sec = ancillary.timestamp / 1000000000ULL;
            timestamp.tv_usec = ancillary.timestamp % 1000000000ULL / 1000;
            if (copy_to_user(control_data, &cmsg, sizeof(cmsg)) < 0 ||
                copy_to_user(control_data + sizeof(cmsg),
                    i == 0 ? (void *)&credentials : (void *)&timestamp,
                    cred_len - sizeof(cmsg)) < 0) return -EFAULT;
            msg.msg_controllen = control_used + cred_len;
            control_used = ((size_t)msg.msg_controllen + sizeof(size_t) - 1) &
                           ~(sizeof(size_t) - 1);
        }
    }
    if (ancillary.rights) {
        nfds = ancillary.rights->count;
        delivered = 0;
        control_error = 0;
        control_used = ((size_t)msg.msg_controllen + sizeof(size_t) - 1) &
                       ~(sizeof(size_t) - 1);
        i = msg.msg_control && control_used <= user_controllen &&
            user_controllen - control_used > sizeof(cmsg) ?
            (user_controllen - control_used - sizeof(cmsg)) / sizeof(int) : 0;
        if (i > nfds) i = nfds;
        if (i) {
            out_fds = kmalloc((size_t)i * sizeof(int));
            if (!out_fds) i = 0;
        } else {
            out_fds = NULL;
        }
        locked = task_fd_lock(current_task);
        for (; delivered < i; delivered++) {
            newfd = task_fd_reserve(current_task);
            if (newfd < 0) break;
            current_task->fds[newfd] = ancillary.rights->entries[delivered];
            current_task->fds[newfd].in_use = 0;
            memset(&ancillary.rights->entries[delivered], 0, sizeof(task_fd_t));
            current_task->fds[newfd].flags &= ~(uint64_t)VFS_O_CLOEXEC;
            if (flags & MSG_CMSG_CLOEXEC) current_task->fds[newfd].flags |= VFS_O_CLOEXEC;
            out_fds[delivered] = newfd;
        }
        if (delivered) {
            memset(&cmsg, 0, sizeof(cmsg));
            needed = sizeof(cmsg) + (size_t)delivered * sizeof(int);
            cmsg.cmsg_len = needed;
            cmsg.cmsg_level = SOL_SOCKET;
            cmsg.cmsg_type = SCM_RIGHTS;
            control_data = (uint8_t *)msg.msg_control + control_used;
            if (copy_to_user(control_data, &cmsg, sizeof(cmsg)) < 0 ||
                copy_to_user(control_data + sizeof(cmsg), out_fds,
                             (size_t)delivered * sizeof(int)) < 0)
                control_error = -EFAULT;
            msg.msg_controllen = control_used + needed;
        }
        if (delivered < nfds) msg.msg_flags |= MSG_CTRUNC;
        if (!control_error && copy_to_user((void *)(uintptr_t)msg_ptr,
                                          &msg, sizeof(msg)) < 0) control_error = -EFAULT;
        if (control_error) spin_lock(&socket_table_lock);
        for (i = 0; i < delivered; i++) {
            __atomic_store_n(&current_task->fds[out_fds[i]].in_use, 1, __ATOMIC_RELEASE);
            if (control_error)
                socket_release_pending_fd(&current_task->fds[out_fds[i]]);
        }
        if (control_error) spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        kfree(out_fds);
        if (control_error) return control_error;
        return is_dgram && (flags & MSG_TRUNC) ? recvd : (int)copied;
    }
    if (copy_to_user((void *)(uintptr_t)msg_ptr, &msg, sizeof(msg)) < 0)
        return -EFAULT;
    return is_dgram && (flags & MSG_TRUNC) ? recvd : (int)copied;
}

static int sys_shutdown(int sockfd, const char *how_ptr, int unused) {
    int how;
    int result;
    int send_fin;
    socket_t *sock;
    int held __attribute__((cleanup(socket_drop_operation))) = -1;
    socket_t *peer;
    tcp_socket_t *tcp;

    (void)unused;
    spin_lock(&socket_table_lock);
    sock = get_socket(sockfd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    
    how = (int)(uintptr_t)how_ptr;
    
    if (sock->state != SOCKSTATE_CONNECTED) {
        spin_unlock(&socket_table_lock);
        return -ENOTCONN;
    }
    
    send_fin = !sock->shut_wr && (how == SHUT_WR || how == SHUT_RDWR);
    switch (how) {
        case SHUT_RD:
            sock->shut_rd = 1;
            break;
        case SHUT_WR:
            sock->shut_wr = 1;
            break;
        case SHUT_RDWR:
            sock->shut_rd = 1;
            sock->shut_wr = 1;
            break;
        default:
            spin_unlock(&socket_table_lock);
            return -EINVAL;
    }

    if ((how == SHUT_WR || how == SHUT_RDWR) &&
        sock->peer_socket >= 0 && sock->peer_socket < socket_capacity) {
        peer = &sockets[sock->peer_socket];
        if (peer->in_use) {
            peer->peer_write_closed = 1;
        }
    }
    tcp = sock->tcp;
    if (tcp && send_fin) {
        held = (int)(sock - sockets);
        sock->descriptor_refs++;
    }
    spin_unlock(&socket_table_lock);
    result = held >= 0 ? tcp_shutdown_write(tcp) : 0;
    if (result != 0) {
        spin_lock(&socket_table_lock);
        sockets[held].shut_wr = 0;
        spin_unlock(&socket_table_lock);
    }
    descriptor_ready_notify();
    return result;
}

void socket_poll_sequence_entry(const task_fd_t *entry, uint64_t *input, uint64_t *output) {
    socket_t *sock;
    socket_t *peer;
    int index;

    *input = 0;
    *output = 0;
    spin_lock(&socket_table_lock);
    index = socket_descriptor_index(entry);
    sock = index >= 0 && index < socket_capacity && sockets[index].in_use ?
           &sockets[index] : NULL;
    if (sock) {
        *input = sock->read_sequence;
        if (sock->tcp) {
            *input = sock->tcp->recv_next;
            *output = sock->tcp->send_una;
        }
        if (sock->udp) *input = __atomic_load_n(&sock->udp->read_sequence, __ATOMIC_ACQUIRE);
        if (sock->peer_socket >= 0 && sock->peer_socket < socket_capacity) {
            peer = &sockets[sock->peer_socket];
            if (peer->in_use) *output = peer->write_sequence;
        }
    }
    spin_unlock(&socket_table_lock);
}

int socket_poll_events_entry(const task_fd_t *entry) {
    int events;
    int readable;
    int writable;
    int index;
    socket_t *sock;
    socket_t *peer;

    spin_lock(&socket_table_lock);
    index = socket_descriptor_index(entry);
    if (index < 0 || index >= socket_capacity || !sockets[index].in_use) {
        spin_unlock(&socket_table_lock);
        return 0;
    }
    sock = &sockets[index];
    if (sock->domain == AF_INET) {
        spin_unlock(&socket_table_lock);
        netif_poll_all();
        spin_lock(&socket_table_lock);
        if (index >= socket_capacity || !sockets[index].in_use) {
            spin_unlock(&socket_table_lock);
            return 0;
        }
        sock = &sockets[index];
    }
    
    events = 0;

    if (sock->state == SOCKSTATE_CONNECTING && sock->tcp) {
        if (sock->tcp->state == TCP_STATE_ESTABLISHED) {
            sock->state = SOCKSTATE_CONNECTED;
        } else if (sock->tcp->state == TCP_STATE_CLOSED) {
            sock->state = SOCKSTATE_CLOSED;
            if (!sock->error) sock->error = ECONNREFUSED;
        }
    }

    socket_recv_lock(sock);
    readable = recv_buf_used(sock) > 0;
    socket_recv_unlock(sock);
    if (readable) {
        events |= 0x01;
    }

    if (sock->tcp && sock->tcp->recv_buffer_head != sock->tcp->recv_buffer_tail) {
        events |= 0x01;
    }
    if (sock->tcp && tcp_receive_closed(sock->tcp)) {
        events |= 0x2001;
        if (sock->tcp->state == TCP_STATE_CLOSED ||
            sock->tcp->state == TCP_STATE_TIME_WAIT)
            events |= 0x10;
    }
    if (sock->udp && udp_socket_pending(sock->udp, NULL)) events |= 0x01;
    
    if (sock->udp || (sock->tcp && sock->state != SOCKSTATE_CONNECTING &&
        (sock->shut_wr || tcp_can_send(sock->tcp) ||
         sock->tcp->state == TCP_STATE_CLOSED))) {
        events |= 0x04;
    } else if (sock->peer_socket >= 0 && sock->peer_socket < socket_capacity) {
        peer = &sockets[sock->peer_socket];
        writable = 0;
        if (peer->in_use && !sock->shut_wr && !peer->shut_rd) {
            socket_recv_lock(peer);
            writable = recv_buf_free(peer) > (sock->type == SOCK_STREAM ?
                                             0 : sizeof(uint64_t));
            socket_recv_unlock(peer);
        }
        if (writable) events |= 0x04;
    }
    
    if (sock->state == SOCKSTATE_LISTENING && sock->backlog_count > 0) {
        events |= 0x01;
    }

    if (sock->state == SOCKSTATE_LISTENING && sock->domain == AF_INET &&
        sock->type == SOCK_STREAM &&
        tcp_accept_pending(sock->local_port)) {
        events |= 0x01;
    }
    
    if (sock->error) {
        events |= 0x08;
    }

    if (sock->shut_rd) {
        events |= 0x10;
    }
    if (sock->domain == AF_UNIX && sock->state == SOCKSTATE_CONNECTED) {
        if (sock->peer_write_closed || sock->peer_socket < 0) events |= 0x2001;
        if (sock->peer_socket < 0) events |= 0x10;
    }
    spin_unlock(&socket_table_lock);
    return events;
}

int is_socket_fd(int fd) {
    int result;

    spin_lock(&socket_table_lock);
    result = get_socket(fd) != NULL;
    spin_unlock(&socket_table_lock);
    return result;
}

#define SIOCGIFADDR    0x8915
#define SIOCGIFNETMASK 0x891b
#define SIOCGIFMTU     0x8921
#define SIOCGIFNAME    0x8910
#define SIOCGIFINDEX   0x8933

int socket_ioctl(int fd, unsigned long request, uint64_t arg) {
    socket_t *sock;
    netif_t *netif;
    uint64_t available;
    int value;
    uint8_t ifreq[32];

    if (!arg) return -EFAULT;
    if (request == FIONBIO) {
        if (copy_from_user(&value, (const void *)(uintptr_t)arg,
                           sizeof(value)) < 0)
            return -EFAULT;
        spin_lock(&socket_table_lock);
        sock = get_socket(fd);
        if (!sock) {
            spin_unlock(&socket_table_lock);
            return -EBADF;
        }
        sock->nonblocking = value ? 1 : 0;
        if (value)
            current_task->fds[fd].flags |= 0x800;
        else
            current_task->fds[fd].flags &= ~0x800UL;
        spin_unlock(&socket_table_lock);
        return 0;
    }
    if (request != FIONREAD) {
        if (request != SIOCGIFADDR && request != SIOCGIFNETMASK &&
            request != SIOCGIFMTU && request != SIOCGIFINDEX &&
            request != SIOCGIFNAME) return -ENOTTY;
        if (copy_from_user(ifreq, (const void *)(uintptr_t)arg,
                           sizeof(ifreq)) < 0)
            return -EFAULT;
        ifreq[15] = 0;
        if (request == SIOCGIFNAME) {
            memcpy(&value, ifreq + 16, sizeof(value));
            netif = netif_find_index((uint32_t)value);
        } else if (ifreq[0])
            netif = netif_find((const char *)ifreq);
        else
            netif = netif_get_default();
        if (!netif) return -ENODEV;
        memset(ifreq + 16, 0, 16);
        if (request == SIOCGIFNAME) {
            memcpy(ifreq, netif->name, sizeof(netif->name));
        } else if (request == SIOCGIFINDEX) {
            value = (int)netif->index;
            memcpy(ifreq + 16, &value, sizeof(value));
        } else if (request == SIOCGIFMTU) {
            value = netif->mtu > INT32_MAX ? INT32_MAX : (int)netif->mtu;
            memcpy(ifreq + 16, &value, sizeof(value));
        } else {
            ipv4_addr_t ip = request == SIOCGIFADDR ? netif->ipv4 :
                                                        netif->netmask;
            ifreq[16] = AF_INET & 0xFF;
            ifreq[17] = (AF_INET >> 8) & 0xFF;
            memcpy(ifreq + 20, &ip, 4);
        }
        if (copy_to_user((void *)(uintptr_t)arg, ifreq, sizeof(ifreq)) < 0)
            return -EFAULT;
        return 0;
    }
    spin_lock(&socket_table_lock);
    sock = get_socket(fd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    socket_recv_lock(sock);
    available = recv_buf_used(sock);
    if (sock->domain == AF_UNIX && sock->type != SOCK_STREAM && available >= sizeof(socket_record_t))
        ring_copy_out(&available, sock->recv_buf, sock->recv_capacity,
                      sock->recv_head, sizeof(available));
    socket_recv_unlock(sock);
    if (sock->tcp)
        available = sock->tcp->recv_buffer_tail -
                    sock->tcp->recv_buffer_head;
    else if (sock->udp)
        udp_socket_pending(sock->udp, &available);
    spin_unlock(&socket_table_lock);
    if (available > INT32_MAX) available = INT32_MAX;
    value = (int)available;
    if (copy_to_user((void *)(uintptr_t)arg, &value, sizeof(value)) < 0)
        return -EFAULT;
    return 0;
}

int socket_write_mode(int fd, const void *buf, int len, int nonblock) {
    if (!len) return 0;
    return socket_send_buffer(fd, buf, len, nonblock ? MSG_DONTWAIT : 0, 0, 0, 1,
                              NULL, NULL);
}

int socket_write_entry(const task_fd_t *entry, const void *buf, int len, int nonblock) {
    if (!len) return 0;
    return socket_send_buffer(-1, buf, len, nonblock ? MSG_DONTWAIT : 0, 0, 0, 1,
                              NULL, entry);
}
int socket_write(int fd, const void *buf, int len) {
    return socket_write_mode(fd, buf, len, 0);
}

int socket_datagram_fd(int fd) {
    socket_t *sock;
    int message;

    spin_lock(&socket_table_lock);
    sock = get_socket(fd);
    message = sock && sock->type != SOCK_STREAM;
    spin_unlock(&socket_table_lock);
    return message;
}

int socket_write_user(int fd, const char *buf, int len) {
    char *data;
    int result;
    socket_t *sock;

    spin_lock(&socket_table_lock);
    sock = get_socket(fd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        return -EBADF;
    }
    if (sock->domain == AF_INET && sock->type == SOCK_DGRAM &&
        len > ETH_MTU - (int)sizeof(ipv4_header_t) - (int)sizeof(udp_header_t)) {
        spin_unlock(&socket_table_lock);
        return -EMSGSIZE;
    }
    spin_unlock(&socket_table_lock);
    data = kmalloc((size_t)len);
    if (!data) return -ENOMEM;
    if (copy_from_user(data, buf, (size_t)len) < 0) {
        kfree(data);
        return -EFAULT;
    }
    result = socket_write(fd, data, len);
    kfree(data);
    if (result == -EPIPE) deliver_signal_to_task(current_task, 13);
    return result;
}

int socket_read(int fd, void *buf, int len) {
    if (!len) return 0;
    return socket_receive_buffer(fd, buf, len, 0, 0, 0, 1, NULL);
}

int socket_close_fd(int fd) {
    int idx;
    int result;

    result = 0;
    spin_lock(&socket_table_lock);
    idx = socket_fd_index(current_task, fd);
    if (idx < 0 || idx >= socket_capacity) result = -EBADF;
    else if (!sockets[idx].in_use) result = -EBADF;
    else {
        memset(&current_task->fds[fd], 0, sizeof(task_fd_t));
        socket_release_index(idx, 1);
        socket_reclaim_storage();
    }
    spin_unlock(&socket_table_lock);
    if (result == 0) {
        task_fd_reclaim_unused(current_task);
        descriptor_ready_notify();
    }
    return result;
}

void socket_close_range(unsigned int first, unsigned int last, int cloexec) {
    unsigned int fd;
    int idx;
    int i;

    if (!current_task) return;
    spin_lock(&socket_table_lock);
    for (i = current_task->fds_capacity - 1; i >= 0; i--) {
        if (!current_task->fds[i].in_use ||
            current_task->fds[i].type != FD_TYPE_SOCKET)
            continue;
        fd = (unsigned int)i;
        if (fd < first || fd > last) continue;
        if (cloexec) {
            current_task->fds[i].flags |= VFS_O_CLOEXEC;
        } else {
            idx = socket_fd_index(current_task, i);
            memset(&current_task->fds[i], 0, sizeof(task_fd_t));
            socket_release_index(idx, 1);
        }
    }
    if (!cloexec) socket_reclaim_storage();
    spin_unlock(&socket_table_lock);
    if (!cloexec) descriptor_ready_notify();
}

#define SOCKET_F_DUPFD       0
#define SOCKET_F_GETFD       1
#define SOCKET_F_SETFD       2
#define SOCKET_F_GETFL       3
#define SOCKET_F_SETFL       4
#define SOCKET_F_DUPFD_CLOEXEC 1030

int socket_fcntl(int fd, int cmd, int arg) {
    socket_t *sock;
    task_fd_t *descriptor;
    int idx;
    int result;
    int locked;

    locked = task_fd_lock(current_task);
    spin_lock(&socket_table_lock);
    sock = get_socket(fd);
    if (!sock) {
        spin_unlock(&socket_table_lock);
        task_fd_unlock(locked);
        return -EBADF;
    }
    descriptor = &current_task->fds[fd];
    idx = socket_fd_index(current_task, fd);
    result = 0;
    switch (cmd) {
        case SOCKET_F_DUPFD:
        case SOCKET_F_DUPFD_CLOEXEC:
            if (arg < 0 || (unsigned long)arg >= task_rlimit_get(current_task, 7, 0)) {
                result = -EINVAL;
                break;
            }
            result = socket_fd_alloc_from(idx,
                         (int)(descriptor->flags & ~(uint64_t)VFS_O_CLOEXEC) |
                         (cmd == SOCKET_F_DUPFD_CLOEXEC ? VFS_O_CLOEXEC : 0), arg);
            if (result >= 0)
                current_task->fds[result].identity = current_task->fds[fd].identity;
            break;
        case SOCKET_F_GETFD:
            result = descriptor->flags & VFS_O_CLOEXEC ? 1 : 0;
            break;
        case SOCKET_F_SETFD:
            if (arg & 1)
                descriptor->flags |= VFS_O_CLOEXEC;
            else
                descriptor->flags &= ~(uint64_t)VFS_O_CLOEXEC;
            break;
        case SOCKET_F_GETFL:
            result = VFS_O_RDWR | (sock->nonblocking ? 0x800 : 0);
            break;
        case SOCKET_F_SETFL:
            sock->nonblocking = (arg & 0x800) ? 1 : 0;
            descriptor->flags = (descriptor->flags & VFS_O_CLOEXEC) |
                                ((uint64_t)arg & ~(uint64_t)VFS_O_CLOEXEC);
            break;
        default:
            result = -EINVAL;
            break;
    }
    spin_unlock(&socket_table_lock);
    task_fd_unlock(locked);
    return result;
}

static void socket_icmp_error(uint8_t proto, uint16_t local_port, int error) {
    int i;

    spin_lock(&socket_table_lock);
    for (i = 0; i < socket_capacity; i++) {
        if (!sockets[i].in_use || sockets[i].domain != AF_INET)
            continue;
        if ((proto == IP_PROTO_TCP && sockets[i].type != SOCK_STREAM) ||
            (proto == IP_PROTO_UDP && sockets[i].type != SOCK_DGRAM))
            continue;
        if (sockets[i].local_port != local_port) continue;
        if (!sockets[i].error) sockets[i].error = error;
    }
    spin_unlock(&socket_table_lock);
    descriptor_ready_notify();
}

void syscalls_socket_init(void) {
    sockets = NULL;
    socket_capacity = 0;
    spinlock_init(&socket_table_lock);
    icmp_register_error_hook(socket_icmp_error);
    
    syscall_table_set(SYSCALL_SOCKET, (void *)(sys_socket));
    syscall_table_set(SYSCALL_SOCKETPAIR, (void *)(sys_socketpair));
    syscall_table_set(SYSCALL_BIND, (void *)(sys_bind));
    syscall_table_set(SYSCALL_CONNECT, (void *)(sys_connect));
    syscall_table_set(SYSCALL_LISTEN, (void *)(sys_listen));
    syscall_table_set(SYSCALL_ACCEPT, (void *)(sys_accept));
    syscall_table_set(SYSCALL_ACCEPT4, (void *)(sys_accept4));
    syscall_table_set(SYSCALL_GETSOCKOPT, (void *)(sys_getsockopt));
    syscall_table_set(SYSCALL_SETSOCKOPT, (void *)(sys_setsockopt));
    syscall_table_set(SYSCALL_GETSOCKNAME, (void *)(sys_getsockname));
    syscall_table_set(SYSCALL_GETPEERNAME, (void *)(sys_getpeername));
    syscall_table_set(SYSCALL_SENDTO, (void *)(sys_sendto));
    syscall_table_set(SYSCALL_SENDMSG, (void *)(sys_sendmsg));
    syscall_table_set(SYSCALL_SENDMMSG, (void *)(sys_sendmmsg));
    syscall_table_set(SYSCALL_RECVFROM, (void *)(sys_recvfrom));
    syscall_table_set(SYSCALL_RECVMSG, (void *)(sys_recvmsg));
    syscall_table_set(SYSCALL_SHUTDOWN, (void *)(sys_shutdown));
}
