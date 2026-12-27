#include <lebirun/drivers/net/ipv4.h>
#include <lebirun/drivers/net/netif.h>
#include <lebirun/drivers/net/ethernet.h>
#include <lebirun/drivers/net/arp.h>
#include <errno.h>
#include <lebirun/drivers/net/icmp.h>
#include <lebirun/drivers/net/udp.h>
#include <lebirun/drivers/net/tcp.h>
#include <lebirun/drivers/net/dhcp.h>
#include <lebirun/mem_map.h>
#include <lebirun/tty.h>
#include <string.h>

static uint16_t ip_id_counter = 1;

void KERNEL_INIT ipv4_init(void) {
    ip_id_counter = 1;
}

uint16_t ipv4_checksum(void *data, uint64_t len) {
    uint64_t sum;
    uint16_t *ptr;

    sum = 0;
    ptr = (uint16_t *)data;

    while (len > 1) {
        sum += *ptr++;
        len -= 2;
    }

    if (len == 1) {
        sum += *((uint8_t *)ptr);
    }

    return inet_cksum_fold(sum);
}

uint16_t ipv4_transport_checksum(ipv4_addr_t src, ipv4_addr_t dest,
                                 uint8_t protocol, uint8_t *data,
                                 uint64_t len) {
    uint64_t sum;
    uint16_t *ptr;
    uint64_t remaining;

    sum = ((uint16_t)src.octets[0] << 8) | src.octets[1];
    sum += ((uint16_t)src.octets[2] << 8) | src.octets[3];
    sum += ((uint16_t)dest.octets[0] << 8) | dest.octets[1];
    sum += ((uint16_t)dest.octets[2] << 8) | dest.octets[3];
    sum += protocol;
    sum += len;

    ptr = (uint16_t *)data;
    remaining = len;
    while (remaining > 1) {
        sum += ntohs(*ptr++);
        remaining -= 2;
    }
    if (remaining == 1)
        sum += *((uint8_t *)ptr) << 8;

    return htons(inet_cksum_fold(sum));
}

int ipv4_is_local(netif_t *netif, ipv4_addr_t ip) {
    uint32_t local;
    uint32_t mask;
    uint32_t target;

    if (!netif) return 0;

    local = ipv4_to_u32(netif->ipv4);
    mask = ipv4_to_u32(netif->netmask);
    target = ipv4_to_u32(ip);

    return (local & mask) == (target & mask);
}

static int ipv4_send_frame_mode(netif_t *netif, ipv4_addr_t dest,
                                uint8_t protocol, uint8_t *frame, uint64_t len,
                                uint8_t ttl, int nonblocking) {
    uint64_t total_len;
    uint8_t *packet;
    ipv4_header_t *ip;
    mac_addr_t dest_mac;
    ipv4_addr_t next_hop;
    netif_t *lo;
    uint8_t *transport;

    if (!netif || !frame) return -1;
    if (len > ETH_MTU - sizeof(ipv4_header_t)) return -1;

    total_len = sizeof(ipv4_header_t) + len;
    packet = frame + ETH_HEADER_LEN;

    ip = (ipv4_header_t *)packet;
    ip->version_ihl = 0x45;
    ip->tos = 0;
    ip->total_length = htons(total_len);
    ip->identification = htons(ip_id_counter++);
    ip->flags_fragment = htons(0x4000);
    ip->ttl = ttl ? ttl : 64;
    ip->protocol = protocol;
    ip->checksum = 0;
    ip->src = netif->ipv4;
    ip->dest = dest;

    ip->checksum = ipv4_checksum(ip, sizeof(ipv4_header_t));

    if (dest.octets[0] == 127) {
        lo = netif_find("lo");
        if (lo && lo->link_up) {
            if (ip->src.octets[0] != 127) {
                ip->src = lo->ipv4;
                transport = packet + sizeof(ipv4_header_t);
                if (protocol == IP_PROTO_UDP && len >= 8) {
                    transport[6] = 0;
                    transport[7] = 0;
                    *(uint16_t *)(transport + 6) = ipv4_transport_checksum(
                        ip->src, dest, protocol, transport, len);
                    if (*(uint16_t *)(transport + 6) == 0)
                        *(uint16_t *)(transport + 6) = 0xFFFF;
                } else if (protocol == IP_PROTO_TCP && len >= 18) {
                    transport[16] = 0;
                    transport[17] = 0;
                    *(uint16_t *)(transport + 16) = ipv4_transport_checksum(
                        ip->src, dest, protocol, transport, len);
                }
                ip->checksum = 0;
                ip->checksum = ipv4_checksum(ip, sizeof(ipv4_header_t));
            }
            ipv4_receive(lo, packet, total_len);
            return 0;
        }
        return -1;
    }

    next_hop = dest;

    if (ipv4_is_broadcast(netif, dest)) {
        dest_mac = MAC_BROADCAST;
    } else {
        if (!ipv4_is_local(netif, dest)) {
            next_hop = netif->gateway;
        }

        if (nonblocking) {
            if (arp_lookup(next_hop, &dest_mac) < 0) {
                arp_request(netif, next_hop);
                return -EAGAIN;
            }
        } else if (arp_resolve(netif, next_hop, &dest_mac) < 0) {
            if (ipv4_eq(next_hop, dest) && !ipv4_eq(netif->gateway, IPV4_ZERO)) {
                next_hop = netif->gateway;
                if (arp_resolve(netif, next_hop, &dest_mac) < 0) {
                    return -1;
                }
            } else {
                return -1;
            }
        }
    }

    return eth_send_frame(netif, dest_mac, ETH_TYPE_IPV4, frame,
                          total_len + ETH_HEADER_LEN);
}

int ipv4_send_frame(netif_t *netif, ipv4_addr_t dest, uint8_t protocol,
                    uint8_t *frame, uint64_t len, uint8_t ttl) {
    return ipv4_send_frame_mode(netif, dest, protocol, frame, len, ttl, 0);
}

int ipv4_try_send_frame(netif_t *netif, ipv4_addr_t dest, uint8_t protocol,
                        uint8_t *frame, uint64_t len, uint8_t ttl) {
    return ipv4_send_frame_mode(netif, dest, protocol, frame, len, ttl, 1);
}

int ipv4_send(netif_t *netif, ipv4_addr_t dest, uint8_t protocol,
              uint8_t *data, uint64_t len, uint8_t ttl) {
    uint8_t *frame;
    int result;

    if (!netif || (!data && len) || len > ETH_MTU - sizeof(ipv4_header_t))
        return -1;
    frame = kmalloc(IPV4_TX_HEADROOM + len);
    if (!frame) return -1;
    if (len) memcpy(frame + IPV4_TX_HEADROOM, data, len);
    result = ipv4_send_frame(netif, dest, protocol, frame, len, ttl);
    kfree(frame);
    return result;
}

void ipv4_receive(netif_t *netif, uint8_t *packet, uint64_t len) {
    ipv4_header_t *ip;
    uint64_t header_len;
    uint16_t total_len;
    uint16_t checksum;
    uint8_t *payload;
    uint64_t payload_len;

    if (!netif || !packet) return;
    if (len < sizeof(ipv4_header_t)) return;

    ip = (ipv4_header_t *)packet;

    if ((ip->version_ihl >> 4) != 4) return;

    header_len = (ip->version_ihl & 0x0F) * 4;
    if (header_len < 20 || header_len > len) return;

    total_len = ntohs(ip->total_length);
    if (total_len < header_len || total_len > len) return;

    if ((ntohs(ip->flags_fragment) & 0x3FFF) != 0) return;

    checksum = ip->checksum;
    ip->checksum = 0;
    if (ipv4_checksum(ip, header_len) != checksum) {
        ip->checksum = checksum;
        return;
    }
    ip->checksum = checksum;

    if (!ipv4_eq(ip->dest, netif->ipv4) &&
        !ipv4_is_broadcast(netif, ip->dest) &&
        !(netif->loopback && ip->dest.octets[0] == 127) &&
        !(ipv4_eq(netif->ipv4, IPV4_ZERO) && !netif->dhcp_configured) &&
        !(!netif->dhcp_configured && dhcp_is_negotiating())) {
        return;
    }

    payload = packet + header_len;
    payload_len = total_len - header_len;

    switch (ip->protocol) {
        case IP_PROTO_ICMP:
            icmp_receive(netif, ip->src, payload, payload_len);
            break;

        case IP_PROTO_UDP:
            udp_receive(netif, ip->src, ip->dest, payload, payload_len);
            break;

        case IP_PROTO_TCP:
            tcp_receive(netif, ip->src, ip->dest, payload, payload_len);
            break;

        default:
            break;
    }
}
