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

#endif
