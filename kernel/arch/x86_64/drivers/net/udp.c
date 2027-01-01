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
#include <lebirun/timekeeping.h>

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
    if (len > UINT16_MAX - sizeof(udp_header_t) ||
        len + sizeof(ipv6_header_t) + sizeof(udp_header_t) >
        (netif->mtu ? netif->mtu : ETH_MTU)) return -90;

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
    ipv6_addr_t source;
    uint64_t timestamp;
    uint32_t scope;
    uint16_t port;
    uint16_t length;
    uint8_t data[];
} udp_datagram_t;

static void udp_queue_datagram(ipv6_addr_t source, uint32_t scope, uint16_t port,
                               ipv4_addr_t dest4, ipv6_addr_t dest6,
                               uint16_t dest_port, int ipv6,
                               const uint8_t *data, uint16_t length) {
    udp_socket_t *sock;
    udp_datagram_t *packet;
    uint64_t flags;
    size_t bytes;
    size_t limit;

    bytes = sizeof(*packet) + length;
    flags = udp_lock_irqsave();
    for (sock = udp_sockets; sock; sock = sock->next) {
        if (sock->local_port != dest_port) continue;
        if (ipv6) {
            if (!sock->ipv6_enabled ||
                (sock->local_scope && sock->local_scope != scope) ||
                (!ipv6_eq(sock->local_ip6, ((ipv6_addr_t){{0}})) &&
                 !ipv6_eq(sock->local_ip6, dest6))) continue;
        } else if (!sock->ipv4_enabled ||
                   (!ipv4_eq(sock->local_ip, IPV4_ZERO) &&
                    !ipv4_eq(sock->local_ip, dest4))) continue;
        if (sock->peer_port && (sock->peer_port != port ||
            !ipv6_eq(sock->peer_ip, source) ||
            (sock->peer_scope && sock->peer_scope != scope))) continue;
        break;
    }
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
    packet->source = source;
    packet->timestamp = timekeeping_realtime_ns();
    packet->scope = scope;
    packet->port = port;
    packet->length = length;
    memcpy(packet->data, data, length);
    if (sock->recv_tail) sock->recv_tail->next = packet;
    else sock->recv_head = packet;
    sock->recv_tail = packet;
    sock->recv_bytes += bytes;
    __atomic_add_fetch(&sock->read_sequence, 1, __ATOMIC_RELEASE);
    udp_lock_irqrestore(flags);
    descriptor_ready_notify_irq();
}

void udp_receive(netif_t *netif, ipv4_addr_t src, ipv4_addr_t dest, uint8_t *data, uint64_t len) {
    udp_header_t *udp;
    uint16_t src_port;
    uint16_t dest_port;
    uint16_t udp_len;
    uint8_t *payload;
    uint64_t payload_len;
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

    udp_queue_datagram(ipv4_mapped_address(src), 0, src_port, dest, ((ipv6_addr_t){{0}}),
                       dest_port, 0, payload, (uint16_t)payload_len);
}

void udp_receive6(netif_t *netif, ipv6_addr_t src, ipv6_addr_t dest, uint8_t *data, uint64_t len) {
    udp_header_t *udp;
    uint16_t src_port;
    uint16_t dest_port;
    uint16_t udp_len;
    uint8_t *payload;
    uint64_t payload_len;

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

    udp_queue_datagram(src, netif->index, src_port, IPV4_ZERO, dest,
                       dest_port, 1, payload, (uint16_t)payload_len);
}

static int udp_local_conflict(const udp_socket_t *a, const udp_socket_t *b) {
    if (a->ipv4_enabled && b->ipv4_enabled &&
        (ipv4_eq(a->local_ip, IPV4_ZERO) || ipv4_eq(b->local_ip, IPV4_ZERO) ||
         ipv4_eq(a->local_ip, b->local_ip))) return 1;
    return a->ipv6_enabled && b->ipv6_enabled &&
           (!a->local_scope || !b->local_scope || a->local_scope == b->local_scope) &&
           (ipv6_eq(a->local_ip6, ((ipv6_addr_t){{0}})) || ipv6_eq(b->local_ip6, ((ipv6_addr_t){{0}})) ||
            ipv6_eq(a->local_ip6, b->local_ip6));
}

static int udp_register_socket(udp_socket_t *sock, uint16_t port) {
    udp_socket_t *existing;
    uint64_t flags;
    uint16_t candidate;
    uint16_t first;

    flags = udp_lock_irqsave();
    candidate = port ? port : udp_ephemeral_port;
    first = candidate;
    for (;;) {
        existing = udp_sockets;
        while (existing && (existing->local_port != candidate ||
                            !udp_local_conflict(existing, sock)))
            existing = existing->next;
        if (!existing) break;
        candidate++;
        if (candidate < 49152) candidate = 49152;
        if (port || candidate == first) {
            udp_lock_irqrestore(flags);
            return -EADDRINUSE;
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
    return 0;
}

udp_socket_t *udp_socket_create(ipv4_addr_t local_ip, uint16_t port, size_t recv_limit) {
    udp_socket_t *sock;

    sock = kmalloc(sizeof(*sock));
    if (!sock) return NULL;
    memset(sock, 0, sizeof(*sock));
    sock->local_ip = local_ip;
    sock->ipv4_enabled = 1;
    sock->ttl = 64;
    sock->recv_limit = recv_limit;
    sock->netif = ipv4_eq(local_ip, IPV4_ZERO) ? netif_get_default() :
                  netif_find_ipv4(local_ip);
    if (!sock->netif || udp_register_socket(sock, port) < 0) {
        kfree(sock);
        return NULL;
    }
    return sock;
}

int udp_socket_create6(ipv6_addr_t address, uint32_t scope, uint16_t port,
                       size_t limit, int v6only, udp_socket_t **result) {
    udp_socket_t *sock;
    netif_t *netif;
    ipv4_addr_t local4;
    int mapped;
    int error;

    mapped = ipv6_is_mapped(address);
    local4 = mapped ? ipv6_mapped_address(address) : IPV4_ZERO;
    if (mapped && (v6only || scope)) return -EADDRNOTAVAIL;
    if (mapped) {
        netif = ipv4_eq(local4, IPV4_ZERO) ? netif_get_default() : netif_find_ipv4(local4);
    } else if (ipv6_eq(address, ((ipv6_addr_t){{0}}))) {
        netif = scope ? netif_find_index(scope) : netif_get_default();
    } else {
        netif = netif_find_ipv6(address, scope);
    }
    if (!netif) return scope ? -ENODEV : -EADDRNOTAVAIL;
    sock = kmalloc(sizeof(*sock));
    if (!sock) return -ENOMEM;
    memset(sock, 0, sizeof(*sock));
    sock->local_ip = local4;
    sock->local_ip6 = address;
    sock->local_scope = scope;
    sock->netif = netif;
    sock->ipv6_enabled = !mapped;
    sock->ipv4_enabled = mapped || (!v6only && !scope && ipv6_eq(address, ((ipv6_addr_t){{0}})));
    sock->ttl = 64;
    sock->recv_limit = limit;
    error = udp_register_socket(sock, port);
    if (error) {
        kfree(sock);
        return error;
    }
    *result = sock;
    return 0;
}

void udp_socket_set_peer(udp_socket_t *sock, ipv6_addr_t address, uint32_t scope,
                         uint16_t port) {
    udp_datagram_t *packet;
    udp_datagram_t *next;
    udp_datagram_t **link;
    uint64_t flags;

    if (!sock) return;
    flags = udp_lock_irqsave();
    sock->peer_ip = address;
    sock->peer_scope = scope;
    sock->peer_port = port;
    link = &sock->recv_head;
    sock->recv_tail = NULL;
    while ((packet = *link)) {
        if (port && (packet->port != port || !ipv6_eq(packet->source, address) ||
            (scope && packet->scope != scope))) {
            next = packet->next;
            sock->recv_bytes -= sizeof(*packet) + packet->length;
            kfree(packet);
            *link = next;
        } else {
            sock->recv_tail = packet;
            link = &packet->next;
        }
    }
    udp_lock_irqrestore(flags);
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

int udp_socket_send(udp_socket_t *sock, ipv4_addr_t dest, uint16_t port,
                    uint8_t *data, uint64_t len) {
    netif_t *netif;
    ipv4_addr_t source;

    if (!sock || !sock->ipv4_enabled) return -EAFNOSUPPORT;
    netif = sock->netif;
    if (dest.octets[0] == 127 && ipv4_eq(sock->local_ip, IPV4_ZERO))
        netif = netif_find("lo");
    if (!netif) return -ENETUNREACH;
    source = ipv4_eq(sock->local_ip, IPV4_ZERO) ? netif->ipv4 : sock->local_ip;
    return udp_send_from(netif, source, dest, sock->local_port, port, data, len, sock->ttl);
}

int udp_socket_send6(udp_socket_t *sock, ipv6_addr_t dest, uint32_t scope,
                     uint16_t port, uint8_t *data, uint64_t len) {
    const ipv6_addr_t loopback = {{[15] = 1}};
    netif_t *netif;
    ipv6_addr_t source;
    udp_header_t *header;
    uint8_t *packet;
    uint64_t length;
    int result;

    if (ipv6_is_mapped(dest)) {
        if (scope) return -EINVAL;
        return udp_socket_send(sock, ipv6_mapped_address(dest), port, data, len);
    }
    if (!sock || !sock->ipv6_enabled) return -EAFNOSUPPORT;
    if (scope && sock->local_scope && sock->local_scope != scope) return -EINVAL;
    netif = scope ? netif_find_index(scope) : sock->netif;
    if (!scope && ipv6_eq(dest, loopback) && ipv6_eq(sock->local_ip6, ((ipv6_addr_t){{0}})))
        netif = netif_find("lo");
    if (!netif) return scope ? -ENODEV : -ENETUNREACH;
    if (len > UINT16_MAX - sizeof(*header) ||
        (netif->mtu && len + sizeof(*header) + sizeof(ipv6_header_t) > netif->mtu))
        return -EMSGSIZE;
    source = sock->local_ip6;
    if (!ipv6_eq(source, ((ipv6_addr_t){{0}})) && netif != sock->netif) return -EADDRNOTAVAIL;
    if (ipv6_eq(source, ((ipv6_addr_t){{0}}))) {
        source = netif->ipv6;
        if (!netif->loopback &&
            (dest.octets[0] == 0xfe && (dest.octets[1] & 0xc0) == 0x80))
            ipv6_create_link_local(netif->mac, &source);
    }
    length = sizeof(*header) + len;
    packet = kmalloc(length);
    if (!packet) return -ENOMEM;
    header = (udp_header_t *)packet;
    header->src_port = htons(sock->local_port);
    header->dest_port = htons(port);
    header->length = htons((uint16_t)length);
    header->checksum = 0;
    if (len) memcpy(packet + sizeof(*header), data, len);
    header->checksum = ipv6_checksum(&source, &dest, IP_PROTO_UDP, packet, length);
    if (!header->checksum) header->checksum = UINT16_MAX;
    result = ipv6_send_from(netif, source, dest, IP_PROTO_UDP, packet, length);
    kfree(packet);
    return result == -1 ? -ENETUNREACH : result;
}

int udp_socket_recv6(udp_socket_t *sock, uint8_t *buffer, uint64_t len,
                     ipv6_addr_t *from, uint32_t *scope, uint16_t *port,
                     uint64_t timeout_ms, int peek, uint64_t *full_len,
                     uint64_t *timestamp) {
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
    if (from) *from = packet->source;
    if (scope) *scope = packet->scope;
    if (port) *port = packet->port;
    if (full_len) *full_len = packet->length;
    if (timestamp) *timestamp = packet->timestamp;
    if (!peek) {
        sock->recv_head = packet->next;
        if (!sock->recv_head) sock->recv_tail = NULL;
        sock->recv_bytes -= sizeof(*packet) + packet->length;
    }
    udp_lock_irqrestore(flags);
    if (!peek) kfree(packet);
    return copy_len;
}


int udp_socket_recv(udp_socket_t *sock, uint8_t *buffer, uint64_t len,
                     ipv4_addr_t *from_ip, uint16_t *from_port, uint64_t timeout_ms,
                     int peek, uint64_t *full_len) {
    ipv6_addr_t source;
    int result;

    result = udp_socket_recv6(sock, buffer, len, &source, NULL, from_port,
                              timeout_ms, peek, full_len, NULL);
    if (result >= 0 && from_ip) *from_ip = ipv6_mapped_address(source);
    return result;
}
