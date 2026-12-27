#ifndef IPV4_H
#define IPV4_H

#include <lebirun/drivers/net/net_types.h>

#define IPV4_TX_HEADROOM (ETH_HEADER_LEN + sizeof(ipv4_header_t))

void ipv4_init(void);
void ipv4_receive(netif_t *netif, uint8_t *packet, uint64_t len);
int ipv4_send(netif_t *netif, ipv4_addr_t dest, uint8_t protocol, uint8_t *data, uint64_t len, uint8_t ttl);
int ipv4_send_frame(netif_t *netif, ipv4_addr_t dest, uint8_t protocol,
                    uint8_t *frame, uint64_t payload_len, uint8_t ttl);
int ipv4_try_send_frame(netif_t *netif, ipv4_addr_t dest, uint8_t protocol,
                        uint8_t *frame, uint64_t len, uint8_t ttl);
uint16_t ipv4_checksum(void *data, uint64_t len);
uint16_t ipv4_transport_checksum(ipv4_addr_t src, ipv4_addr_t dest,
                                 uint8_t protocol, uint8_t *data,
                                 uint64_t len);
int ipv4_is_local(netif_t *netif, ipv4_addr_t ip);

static inline int ipv4_is_broadcast(netif_t *netif, ipv4_addr_t ip) {
    uint32_t mask;
    uint32_t local;

    if (ipv4_eq(ip, IPV4_BROADCAST)) return 1;
    if (!netif || netif->loopback || ipv4_eq(netif->ipv4, IPV4_ZERO)) return 0;
    mask = ipv4_to_u32(netif->netmask);
    local = ipv4_to_u32(netif->ipv4);
    return mask && mask != UINT32_MAX && mask != UINT32_MAX - 1 &&
           ipv4_to_u32(ip) == ((local & mask) | ~mask);
}

#endif
