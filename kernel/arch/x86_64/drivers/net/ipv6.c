#include <lebirun/drivers/net/ipv6.h>
#include <lebirun/drivers/net/ethernet.h>
#include <lebirun/drivers/net/icmpv6.h>
#include <lebirun/drivers/net/udp.h>
#include <lebirun/mem_map.h>
#include <lebirun/tty.h>
#include <lebirun/spinlock.h>
#include <lebirun/pit.h>
#include <errno.h>
#include <string.h>

#define IPV6_NEIGHBOR_TTL       300000

typedef struct {
    netif_t *netif;
    ipv6_addr_t ip;
    mac_addr_t mac;
    uint64_t timestamp;
    uint8_t valid;
} ipv6_neighbor_entry_t;

extern uint64_t net_get_ticks(void);

static ipv6_neighbor_entry_t *ipv6_neighbors;
static int ipv6_neighbor_capacity;
static spinlock_t ipv6_lock;

static int ipv6_is_zero_addr(ipv6_addr_t ip) {
    int i;

    for (i = 0; i < 16; i++) {
        if (ip.octets[i] != 0) return 0;
    }
    return 1;
}

static int ipv6_is_multicast(ipv6_addr_t ip) {
    return ip.octets[0] == 0xff;
}

static int ipv6_is_link_local(ipv6_addr_t ip) {
    return ip.octets[0] == 0xfe && (ip.octets[1] & 0xc0) == 0x80;
}

static int ipv6_prefix_match(ipv6_addr_t a, ipv6_addr_t b, uint8_t prefix) {
    int full;
    int rem;
    int i;
    uint8_t mask;

    if (prefix == 0) return 1;
    if (prefix > 128) prefix = 128;

    full = prefix / 8;
    rem = prefix % 8;

    for (i = 0; i < full; i++) {
        if (a.octets[i] != b.octets[i]) return 0;
    }

    if (rem == 0) return 1;

    mask = (uint8_t)(0xff << (8 - rem));
    return (a.octets[full] & mask) == (b.octets[full] & mask);
}

static void ipv6_multicast_mac(ipv6_addr_t ip, mac_addr_t *mac) {
    mac->addr[0] = 0x33;
    mac->addr[1] = 0x33;
    mac->addr[2] = ip.octets[12];
    mac->addr[3] = ip.octets[13];
    mac->addr[4] = ip.octets[14];
    mac->addr[5] = ip.octets[15];
}

static uint64_t ipv6_lock_irqsave(void) {
    uint64_t flags;

    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spin_lock(&ipv6_lock);
    return flags;
}

static void ipv6_unlock_irqrestore(uint64_t flags) {
    spin_unlock(&ipv6_lock);
    if (flags & (1ULL << 9)) __asm__ volatile ("sti" ::: "memory");
}

void ipv6_update_gateway(netif_t *netif, ipv6_addr_t gateway, uint64_t expiry,
                         int advertisement) {
    uint64_t flags;

    flags = ipv6_lock_irqsave();
    if (!advertisement || expiry) {
        if (!advertisement || netif->ipv6_gateway_expiry ||
            ipv6_is_zero_addr(netif->ipv6_gateway)) {
            netif->ipv6_gateway = gateway;
            netif->ipv6_gateway_expiry = expiry;
        }
    } else if (netif->ipv6_gateway_expiry && ipv6_eq(netif->ipv6_gateway, gateway)) {
        memset(&netif->ipv6_gateway, 0, sizeof(netif->ipv6_gateway));
        netif->ipv6_gateway_expiry = 0;
    }
    ipv6_unlock_irqrestore(flags);
}

static ipv6_addr_t ipv6_next_hop(netif_t *netif, ipv6_addr_t dest) {
    uint64_t flags;

    if (ipv6_is_multicast(dest) || ipv6_is_link_local(dest) ||
        (netif->ipv6_prefix > 0 && ipv6_prefix_match(netif->ipv6, dest, netif->ipv6_prefix)))
        return dest;
    flags = ipv6_lock_irqsave();
    if (!ipv6_is_zero_addr(netif->ipv6_gateway) &&
        (!netif->ipv6_gateway_expiry || net_get_ticks() < netif->ipv6_gateway_expiry))
        dest = netif->ipv6_gateway;
    ipv6_unlock_irqrestore(flags);
    return dest;
}

void KERNEL_INIT ipv6_init(void) {
    ipv6_neighbors = NULL;
    ipv6_neighbor_capacity = 0;
}

static int ipv6_neighbor_ensure_cache(void) {
    ipv6_neighbor_entry_t *new_neighbors;
    int new_capacity;

    if (ipv6_neighbors) return 0;

    new_capacity = 4;
    new_neighbors = (ipv6_neighbor_entry_t *)kmalloc((uint64_t)new_capacity * sizeof(ipv6_neighbor_entry_t));
    if (!new_neighbors) return -1;

    memset(new_neighbors, 0, (uint64_t)new_capacity * sizeof(ipv6_neighbor_entry_t));
    ipv6_neighbors = new_neighbors;
    ipv6_neighbor_capacity = new_capacity;
    return 0;
}

static int ipv6_neighbor_grow_cache(void) {
    ipv6_neighbor_entry_t *new_neighbors;
    int new_capacity;

    new_neighbors = krealloc_grow_array(ipv6_neighbors, ipv6_neighbor_capacity,
                                         &new_capacity, 4,
                                         sizeof(*new_neighbors));
    if (!new_neighbors) return -1;
    ipv6_neighbors = new_neighbors;
    ipv6_neighbor_capacity = new_capacity;
    return 0;
}

void ipv6_neighbor_update(netif_t *netif, ipv6_addr_t ip, mac_addr_t mac) {
    int i;
    int free_idx;
    int oldest_idx;
    uint64_t oldest_age;
    uint64_t age;
    uint64_t flags;
    uint64_t now;
    uint64_t ttl;
    int old_capacity;

    if (ipv6_is_multicast(ip) || ipv6_is_zero_addr(ip)) return;
    ttl = pit_ms_to_ticks(IPV6_NEIGHBOR_TTL);
    flags = ipv6_lock_irqsave();
    if (ipv6_neighbor_ensure_cache() < 0) {
        ipv6_unlock_irqrestore(flags);
        return;
    }
    now = net_get_ticks();

    free_idx = -1;
    oldest_idx = 0;
    oldest_age = 0;

    for (i = 0; i < ipv6_neighbor_capacity; i++) {
        if (ipv6_neighbors[i].valid && ipv6_neighbors[i].netif == netif &&
            ipv6_eq(ipv6_neighbors[i].ip, ip)) {
            ipv6_neighbors[i].mac = mac;
            ipv6_neighbors[i].timestamp = now;
            ipv6_unlock_irqrestore(flags);
            return;
        }
        age = now - ipv6_neighbors[i].timestamp;
        if ((!ipv6_neighbors[i].valid || age >= ttl) && free_idx < 0)
            free_idx = i;
        if (ipv6_neighbors[i].valid) {
            if (age > oldest_age) {
                oldest_age = age;
                oldest_idx = i;
            }
        }
    }

    if (free_idx < 0) {
        old_capacity = ipv6_neighbor_capacity;
        if (ipv6_neighbor_grow_cache() == 0) free_idx = old_capacity;
    }
    if (free_idx < 0) free_idx = oldest_idx;
    ipv6_neighbors[free_idx].netif = netif;
    ipv6_neighbors[free_idx].ip = ip;
    ipv6_neighbors[free_idx].mac = mac;
    ipv6_neighbors[free_idx].timestamp = now;
    ipv6_neighbors[free_idx].valid = 1;
    ipv6_unlock_irqrestore(flags);
}

int ipv6_neighbor_lookup(netif_t *netif, ipv6_addr_t ip, mac_addr_t *mac) {
    uint64_t flags;
    uint64_t now;
    uint64_t ttl;
    int i;
    int result;

    if (!mac) return -1;
    ttl = pit_ms_to_ticks(IPV6_NEIGHBOR_TTL);
    now = net_get_ticks();
    flags = ipv6_lock_irqsave();
    result = -1;
    for (i = 0; i < ipv6_neighbor_capacity; i++) {
        if (!ipv6_neighbors[i].valid || ipv6_neighbors[i].netif != netif ||
            !ipv6_eq(ipv6_neighbors[i].ip, ip)) continue;
        if (now - ipv6_neighbors[i].timestamp >= ttl) {
            ipv6_neighbors[i].valid = 0;
        } else {
            *mac = ipv6_neighbors[i].mac;
            result = 0;
        }
        break;
    }
    ipv6_unlock_irqrestore(flags);
    return result;
}

void ipv6_create_link_local(mac_addr_t mac, ipv6_addr_t *out) {
    memset(out, 0, sizeof(ipv6_addr_t));
    out->octets[0] = 0xfe;
    out->octets[1] = 0x80;
    out->octets[8] = mac.addr[0] ^ 0x02;
    out->octets[9] = mac.addr[1];
    out->octets[10] = mac.addr[2];
    out->octets[11] = 0xff;
    out->octets[12] = 0xfe;
    out->octets[13] = mac.addr[3];
    out->octets[14] = mac.addr[4];
    out->octets[15] = mac.addr[5];
}

uint16_t ipv6_checksum(ipv6_addr_t *src, ipv6_addr_t *dest, uint8_t next_header, uint8_t *data, uint64_t len) {
    uint64_t sum;
    uint16_t *ptr;
    uint64_t data_len;
    int i;

    sum = 0;

    ptr = (uint16_t *)src->octets;
    for (i = 0; i < 8; i++) {
        sum += ntohs(ptr[i]);
    }

    ptr = (uint16_t *)dest->octets;
    for (i = 0; i < 8; i++) {
        sum += ntohs(ptr[i]);
    }

    sum += (len >> 16) & 0xffff;
    sum += len & 0xffff;
    sum += next_header;

    ptr = (uint16_t *)data;
    data_len = len;
    while (data_len > 1) {
        sum += ntohs(*ptr++);
        data_len -= 2;
    }

    if (data_len == 1) {
        sum += (*((uint8_t *)ptr)) << 8;
    }

    return htons(inet_cksum_fold(sum));
}

int ipv6_send_from(netif_t *netif, ipv6_addr_t source, ipv6_addr_t dest,
                   uint8_t next_header, uint8_t *data, uint64_t len) {
    uint64_t total_len;
    uint8_t *packet;
    ipv6_header_t *ip6;
    mac_addr_t dest_mac = {{0}};
    ipv6_addr_t lookup_ip;
    int result;

    if (!netif || (!data && len != 0)) return -1;
    if (len > UINT16_MAX ||
        len + sizeof(ipv6_header_t) > (netif->mtu ? netif->mtu : ETH_MTU)) return -90;

    if (netif->loopback) {
        if (!ipv6_eq(dest, netif->ipv6)) return -1;
    } else if (ipv6_is_multicast(dest)) {
        ipv6_multicast_mac(dest, &dest_mac);
    } else {
        lookup_ip = ipv6_next_hop(netif, dest);
        if (ipv6_neighbor_lookup(netif, lookup_ip, &dest_mac) < 0) {
            icmpv6_send_neighbor_solicitation(netif, lookup_ip);
            return -EAGAIN;
        }
    }

    total_len = sizeof(ipv6_header_t) + len;
    packet = (uint8_t *)kmalloc(total_len);
    if (!packet) return -1;

    ip6 = (ipv6_header_t *)packet;
    ip6->version_tc_flow = htonl(0x60000000);
    ip6->payload_length = htons(len);
    ip6->next_header = next_header;
    ip6->hop_limit = next_header == IP_PROTO_ICMPV6 && len &&
                     data[0] >= 133 && data[0] <= 137 ? 255 : 64;
    ip6->src = source;
    ip6->dest = dest;

    memcpy(packet + sizeof(ipv6_header_t), data, len);

    if (netif->loopback) {
        ipv6_receive(netif, packet, total_len, NULL);
        result = 0;
    } else {
        result = eth_send(netif, dest_mac, ETH_TYPE_IPV6, packet, total_len);
    }
    kfree(packet);

    return result;
}

int ipv6_send(netif_t *netif, ipv6_addr_t dest, uint8_t next_header,
              uint8_t *data, uint64_t len) {
    if (!netif) return -1;
    return ipv6_send_from(netif, netif->ipv6, dest, next_header, data, len);
}

void ipv6_receive(netif_t *netif, uint8_t *packet, uint64_t len, mac_addr_t *src_mac) {
    ipv6_header_t *ip6;
    uint32_t version_tc_flow;
    uint16_t payload_len;
    uint8_t *payload;
    ipv6_addr_t all_nodes;
    ipv6_addr_t local;
    uint16_t extension_length;
    uint8_t next_header;
    int deliver;

    if (!netif || !packet) return;
    if (len < sizeof(ipv6_header_t)) return;

    ip6 = (ipv6_header_t *)packet;

    version_tc_flow = ntohl(ip6->version_tc_flow);
    if ((version_tc_flow >> 28) != 6) return;

    payload_len = ntohs(ip6->payload_length);
    if (sizeof(ipv6_header_t) + payload_len > len) return;

    memset(&all_nodes, 0, sizeof(all_nodes));
    all_nodes.octets[0] = 0xff;
    all_nodes.octets[1] = 0x02;
    all_nodes.octets[15] = 0x01;

    deliver = 0;
    if (ipv6_eq(ip6->dest, netif->ipv6)) deliver = 1;
    if (ipv6_eq(ip6->dest, all_nodes)) deliver = 1;
    if (!netif->loopback) {
        ipv6_create_link_local(netif->mac, &local);
        if (ipv6_eq(ip6->dest, local)) deliver = 1;
    }
    if (ipv6_is_multicast(ip6->dest) && ip6->dest.octets[11] == 0x01 && ip6->dest.octets[12] == 0xff &&
        ip6->dest.octets[13] == netif->ipv6.octets[13] &&
        ip6->dest.octets[14] == netif->ipv6.octets[14] &&
        ip6->dest.octets[15] == netif->ipv6.octets[15]) deliver = 1;

    if (!deliver) return;

    payload = packet + sizeof(ipv6_header_t);
    next_header = ip6->next_header;
    for (;;) {
        if (next_header == 44) {
            if (payload_len < 8 || payload[2] || (payload[3] & 0xf9)) return;
            extension_length = 8;
        } else if (next_header == 0 || next_header == 43 || next_header == 60) {
            if (payload_len < 8 || (next_header == 43 && payload[3]) ||
                (next_header == 0 && payload != packet + sizeof(ipv6_header_t)))
                return;
            extension_length = ((uint16_t)payload[1] + 1) * 8;
            if (extension_length > payload_len) return;
        } else {
            break;
        }
        next_header = payload[0];
        payload += extension_length;
        payload_len -= extension_length;
    }

    if (next_header == IP_PROTO_ICMPV6) {
        if (payload_len < sizeof(icmpv6_header_t) ||
            ipv6_checksum(&ip6->src, &ip6->dest, IP_PROTO_ICMPV6, payload, payload_len))
            return;
        if (payload[0] >= 133 && payload[0] <= 137 &&
            (ip6->hop_limit != 255 || payload[1])) return;
    }
    if (src_mac) ipv6_neighbor_update(netif, ip6->src, *src_mac);
    switch (next_header) {
        case IP_PROTO_ICMPV6:
            icmpv6_receive(netif, &ip6->src, payload, payload_len, src_mac);
            break;

        case IP_PROTO_UDP:
            udp_receive6(netif, ip6->src, ip6->dest, payload, payload_len);
            break;

        default:
            break;
    }
}
