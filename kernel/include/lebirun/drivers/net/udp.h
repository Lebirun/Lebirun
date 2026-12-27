#ifndef UDP_H
#define UDP_H

#include <lebirun/drivers/net/net_types.h>

void udp_init(void);
void udp_receive(netif_t *netif, ipv4_addr_t src, ipv4_addr_t dest, uint8_t *data, uint64_t len);
int udp_send(netif_t *netif, ipv4_addr_t dest, uint16_t src_port, uint16_t dest_port, uint8_t *data, uint64_t len);
int udp_send_from(netif_t *netif, ipv4_addr_t src, ipv4_addr_t dest, uint16_t src_port, uint16_t dest_port, uint8_t *data, uint64_t len, uint8_t ttl);
int udp_send6(netif_t *netif, ipv6_addr_t dest, uint16_t src_port, uint16_t dest_port, uint8_t *data, uint64_t len);
void udp_receive6(netif_t *netif, ipv6_addr_t src, ipv6_addr_t dest, uint8_t *data, uint64_t len);

typedef struct udp_port_hook {
    int (*port_active)(uint16_t port);
    void (*receive4)(uint16_t local_port, uint32_t src_ipv4, uint16_t src_port, const uint8_t *packet, uint64_t len);
    void (*receive6)(uint16_t local_port, const ipv6_addr_t *src_ipv6, uint16_t src_port, const uint8_t *packet, uint64_t len);
} udp_port_hook_t;

int udp_register_port_hook(const udp_port_hook_t *hook);
void udp_unregister_port_hook(const udp_port_hook_t *hook);

int udp_socket_create6(ipv6_addr_t address, uint32_t scope, uint16_t port,
                       size_t limit, int v6only, udp_socket_t **result);
void udp_socket_set_peer(udp_socket_t *sock, ipv6_addr_t address, uint32_t scope,
                         uint16_t port);
int udp_socket_send6(udp_socket_t *sock, ipv6_addr_t dest, uint32_t scope,
                     uint16_t port, uint8_t *data, uint64_t len);
int udp_socket_recv6(udp_socket_t *sock, uint8_t *buffer, uint64_t len,
                     ipv6_addr_t *from, uint32_t *scope, uint16_t *port,
                     uint64_t timeout_ms, int peek, uint64_t *full_len,
                     uint64_t *timestamp);
udp_socket_t *udp_socket_create(ipv4_addr_t local_ip, uint16_t port, size_t recv_limit);
int udp_socket_pending(udp_socket_t *sock, uint64_t *length);
void udp_socket_close(udp_socket_t *sock);
int udp_socket_send(udp_socket_t *sock, ipv4_addr_t dest, uint16_t port, uint8_t *data, uint64_t len);
int udp_socket_recv(udp_socket_t *sock, uint8_t *buffer, uint64_t len, ipv4_addr_t *from_ip, uint16_t *from_port, uint64_t timeout_ms, int peek, uint64_t *full_len);

#endif
