#include <lebirun/drivers/net/udp.h>
#include <lebirun/drivers/net/ipv4.h>
#include <lebirun/drivers/net/ipv6.h>
#include <lebirun/drivers/net/dhcp.h>
#include <lebirun/drivers/net/dns.h>
#include <lebirun/drivers/net/net.h>
#include <lebirun/mem_map.h>
#include <lebirun/tty.h>
#include <lebirun/pit.h>
#include <lebirun/task.h>
#include <lebirun/spinlock.h>
#include <string.h>
#include <errno.h>

static udp_socket_t *udp_sockets = NULL;
static spinlock_t udp_lock = {0};
static uint64_t udp_lock_irqsave(void) {
    uint64_t f;
    __asm__ volatile ("pushf; pop %0; cli" : "=r"(f) :: "memory");
    spin_lock(&udp_lock);
    return f;
}
static void udp_lock_irqrestore(uint64_t f) {
    spin_unlock(&udp_lock);
    if (f & (1 << 9)) __asm__ volatile ("sti" ::: "memory");
}
static uint16_t udp_ephemeral_port = 49152;
static const udp_port_hook_t *udp_port_hook;

void KERNEL_INIT udp_init(void) {
    udp_sockets = NULL;
    udp_ephemeral_port = 49152;
    udp_port_hook = NULL;
}

int udp_register_port_hook(const udp_port_hook_t *hook) {
    if (!hook) return -1;
    if (udp_port_hook && udp_port_hook != hook) return -2;
    udp_port_hook = hook;
    return 0;
}

void udp_unregister_port_hook(const udp_port_hook_t *hook) {
    if (udp_port_hook == hook) udp_port_hook = NULL;
}

int udp_send(netif_t *netif, ipv4_addr_t dest, uint16_t src_port, uint16_t dest_port, uint8_t *data, uint64_t len) {
    if (!netif) return -1;
    return udp_send_from(netif, netif->ipv4, dest, src_port, dest_port, data, len, 64);
}

int udp_send_from(netif_t *netif, ipv4_addr_t src, ipv4_addr_t dest, uint16_t src_port, uint16_t dest_port, uint8_t *data, uint64_t len, uint8_t ttl) {
    uint64_t udp_len;
    uint8_t *frame;
    uint8_t *packet;
    udp_header_t *udp;
    int result;

    if (!netif || (!data && len != 0)) return -1;
    if (len > ETH_MTU - sizeof(ipv4_header_t) - sizeof(udp_header_t) ||
        (netif->mtu > 0 && len + sizeof(ipv4_header_t) + sizeof(udp_header_t) > netif->mtu))
        return -90;

    udp_len = sizeof(udp_header_t) + len;
    frame = kmalloc(IPV4_TX_HEADROOM + udp_len);
    if (!frame) return -1;
    packet = frame + IPV4_TX_HEADROOM;

    udp = (udp_header_t *)packet;
    udp->src_port = htons(src_port);
    udp->dest_port = htons(dest_port);
    udp->length = htons(udp_len);
    udp->checksum = 0;

    memcpy(packet + sizeof(udp_header_t), data, len);

    udp->checksum = ipv4_transport_checksum(src, dest, IP_PROTO_UDP,
                                            packet, udp_len);
    if (udp->checksum == 0) udp->checksum = 0xFFFF;

    result = ipv4_send_frame(netif, dest, IP_PROTO_UDP, frame, udp_len, ttl);
    kfree(frame);

    return result;
}

int udp_send6(netif_t *netif, ipv6_addr_t dest, uint16_t src_port, uint16_t dest_port, uint8_t *data, uint64_t len) {
    uint64_t udp_len;
    uint8_t *packet;
    udp_header_t *udp;
    int result;

    if (!netif || (!data && len != 0)) return -1;
    if (len > UINT16_MAX - sizeof(udp_header_t)) return -1;

    udp_len = sizeof(udp_header_t) + len;
    packet = (uint8_t *)kmalloc(udp_len);
    if (!packet) return -1;

    udp = (udp_header_t *)packet;
    udp->src_port = htons(src_port);
    udp->dest_port = htons(dest_port);
    udp->length = htons(udp_len);
    udp->checksum = 0;

    memcpy(packet + sizeof(udp_header_t), data, len);

    udp->checksum = ipv6_checksum(&netif->ipv6, &dest, IP_PROTO_UDP,
                                  packet, udp_len);
    if (udp->checksum == 0) udp->checksum = 0xFFFF;

    result = ipv6_send(netif, dest, IP_PROTO_UDP, packet, udp_len);
    kfree(packet);

    return result;
}

typedef struct udp_datagram {
    struct udp_datagram *next;
    ipv4_addr_t source;
    uint16_t port;
    uint16_t length;
    uint8_t data[];
} udp_datagram_t;

void udp_receive(netif_t *netif, ipv4_addr_t src, ipv4_addr_t dest, uint8_t *data, uint64_t len) {
    udp_header_t *udp;
    uint16_t src_port;
    uint16_t dest_port;
    uint16_t udp_len;
    uint8_t *payload;
    uint64_t payload_len;
    udp_socket_t *sock;
    uint64_t flags;
    size_t bytes;
    size_t limit;
    udp_datagram_t *packet;

    (void)dest;
    if (!netif || !data || len < sizeof(udp_header_t)) return;

    udp = (udp_header_t *)data;
    src_port = ntohs(udp->src_port);
    dest_port = ntohs(udp->dest_port);
    udp_len = ntohs(udp->length);

    if (udp_len < sizeof(udp_header_t) || udp_len > len) return;
    if (udp->checksum != 0 &&
        ipv4_transport_checksum(src, dest, IP_PROTO_UDP, data, udp_len) != 0)
        return;

    payload = data + sizeof(udp_header_t);
    payload_len = udp_len - sizeof(udp_header_t);

    if (dest_port == DHCP_CLIENT_PORT) {
        dhcp_receive(netif, payload, payload_len);
        return;
    }

    if (src_port == DNS_PORT) {
        dns_receive(netif, src, src_port, payload, payload_len);
    }

    if (udp_port_hook && udp_port_hook->port_active && udp_port_hook->receive4 && udp_port_hook->port_active(dest_port)) {
        udp_port_hook->receive4(dest_port, ipv4_to_u32(src), src_port, payload, payload_len);
        return;
    }

    bytes = sizeof(*packet) + payload_len;
    flags = udp_lock_irqsave();
    sock = udp_sockets;
    while (sock && sock->local_port != dest_port) sock = sock->next;
    limit = sock ? __atomic_load_n(&sock->recv_limit, __ATOMIC_RELAXED) : 0;
    if (!sock || (sock->recv_head && (sock->recv_bytes > limit ||
        bytes > limit - sock->recv_bytes))) {
        udp_lock_irqrestore(flags);
        return;
    }
    packet = kmalloc(bytes);
    if (!packet) {
        udp_lock_irqrestore(flags);
        return;
    }
    packet->next = NULL;
    packet->source = src;
    packet->port = src_port;
    packet->length = payload_len;
    memcpy(packet->data, payload, payload_len);
    if (sock->recv_tail) sock->recv_tail->next = packet;
    else sock->recv_head = packet;
    sock->recv_tail = packet;
    sock->recv_bytes += bytes;
    __atomic_add_fetch(&sock->read_sequence, 1, __ATOMIC_RELEASE);
    udp_lock_irqrestore(flags);
    descriptor_ready_notify_irq();
}

void udp_receive6(netif_t *netif, ipv6_addr_t src, ipv6_addr_t dest, uint8_t *data, uint64_t len) {
    udp_header_t *udp;
    uint16_t src_port;
    uint16_t dest_port;
    uint16_t udp_len;
    uint8_t *payload;
    uint64_t payload_len;

    (void)dest;
    if (!netif || !data || len < sizeof(udp_header_t)) return;

    udp = (udp_header_t *)data;
    src_port = ntohs(udp->src_port);
    dest_port = ntohs(udp->dest_port);
    udp_len = ntohs(udp->length);

    if (udp_len < sizeof(udp_header_t) || udp_len > len) return;
    if (udp->checksum == 0 ||
        ipv6_checksum(&src, &dest, IP_PROTO_UDP, data, udp_len) != 0)
        return;

    payload = data + sizeof(udp_header_t);
    payload_len = udp_len - sizeof(udp_header_t);

    if (src_port == DNS_PORT) {
        dns_receive6(netif, &src, src_port, payload, payload_len);
    }

    if (udp_port_hook && udp_port_hook->port_active && udp_port_hook->receive6 && udp_port_hook->port_active(dest_port)) {
        udp_port_hook->receive6(dest_port, &src, src_port, payload, payload_len);
        return;
    }

    (void)src;
    (void)src_port;
    (void)dest_port;
    (void)payload;
    (void)payload_len;
}

udp_socket_t *udp_socket_create(uint16_t port, size_t recv_limit) {
    udp_socket_t *sock;
    udp_socket_t *existing;
    uint64_t flags;
    uint16_t candidate;
    uint16_t first;

    sock = (udp_socket_t *)kmalloc(sizeof(udp_socket_t));
    if (!sock) return NULL;
    memset(sock, 0, sizeof(udp_socket_t));
    sock->ttl = 64;
    sock->recv_limit = recv_limit;
    sock->netif = netif_get_default();

    flags = udp_lock_irqsave();
    candidate = port ? port : udp_ephemeral_port;
    first = candidate;
    for (;;) {
        existing = udp_sockets;
        while (existing && existing->local_port != candidate)
            existing = existing->next;
        if (!existing) break;
        if (port) {
            udp_lock_irqrestore(flags);
            kfree(sock);
            return NULL;
        }
        candidate++;
        if (candidate < 49152) candidate = 49152;
        if (candidate == first) {
            udp_lock_irqrestore(flags);
            kfree(sock);
            return NULL;
        }
    }
    if (!port) {
        udp_ephemeral_port = candidate + 1;
        if (udp_ephemeral_port < 49152) udp_ephemeral_port = 49152;
    }
    sock->local_port = candidate;
    sock->next = udp_sockets;
    udp_sockets = sock;
    udp_lock_irqrestore(flags);
    return sock;
}

void udp_socket_close(udp_socket_t *sock) {
    udp_socket_t **prev;
    udp_mcast_t *mc;
    udp_mcast_t *next;
    udp_datagram_t *packet;
    uint64_t flags;

    if (!sock) return;

    flags = udp_lock_irqsave();
    prev = &udp_sockets;
    while (*prev) {
        if (*prev == sock) {
            *prev = sock->next;
            break;
        }
        prev = &(*prev)->next;
    }
    udp_lock_irqrestore(flags);

    mc = sock->mcast;
    while (mc) {
        next = mc->next;
        kfree(mc);
        mc = next;
    }
    sock->mcast = NULL;
    while ((packet = sock->recv_head)) {
        sock->recv_head = packet->next;
        kfree(packet);
    }
    kfree(sock);
}

int udp_socket_pending(udp_socket_t *sock, uint64_t *length) {
    uint64_t flags;
    int pending;

    flags = udp_lock_irqsave();
    pending = sock->recv_head != NULL;
    if (length) *length = pending ? sock->recv_head->length : 0;
    udp_lock_irqrestore(flags);
    return pending;
}

int udp_socket_send(udp_socket_t *sock, ipv4_addr_t dest, uint16_t port, uint8_t *data, uint64_t len) {
    if (!sock || !sock->netif) return -1;
    return udp_send_from(sock->netif, sock->netif->ipv4, dest, sock->local_port, port, data, len, sock->ttl);
}

int udp_socket_recv(udp_socket_t *sock, uint8_t *buffer, uint64_t len, ipv4_addr_t *from_ip, uint16_t *from_port, uint64_t timeout_ms, int peek, uint64_t *full_len) {
    uint64_t timeout_ticks;
    uint64_t start;
    uint64_t copy_len;
    uint64_t flags;
    udp_datagram_t *packet;

    if (!sock || (!buffer && len)) return -EINVAL;
    timeout_ticks = pit_ms_to_ticks(timeout_ms);
    start = pit_get_ticks();

    for (;;) {
        flags = udp_lock_irqsave();
        packet = sock->recv_head;
        if (packet) break;
        udp_lock_irqrestore(flags);
        if (timeout_ms == 0 || (timeout_ms != UINT64_MAX &&
            pit_get_ticks() - start >= timeout_ticks)) return -EAGAIN;
        if (task_has_pending_signals()) return -EINTR;
        __asm__ volatile("sti");
        netif_poll_all();
        schedule();
    }

    copy_len = packet->length < len ? packet->length : len;
    if (copy_len) memcpy(buffer, packet->data, copy_len);
    if (from_ip) *from_ip = packet->source;
    if (from_port) *from_port = packet->port;
    if (full_len) *full_len = packet->length;
    if (!peek) {
        sock->recv_head = packet->next;
        if (!sock->recv_head) sock->recv_tail = NULL;
        sock->recv_bytes -= sizeof(*packet) + packet->length;
    }
    udp_lock_irqrestore(flags);
    if (!peek) kfree(packet);
    return copy_len;
}
