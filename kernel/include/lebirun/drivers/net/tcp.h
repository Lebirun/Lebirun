#ifndef TCP_H
#define TCP_H

#include <lebirun/drivers/net/net_types.h>

void tcp_init(void);
void tcp_receive(netif_t *netif, ipv4_addr_t src, ipv4_addr_t dest, uint8_t *data, uint64_t len);
void tcp_tick(void);

tcp_socket_t *tcp_socket_create(void);
void tcp_socket_close(tcp_socket_t *sock);
int tcp_listen(uint16_t port, int backlog);
int tcp_update_listen(uint16_t port, int backlog);
void tcp_unlisten(uint16_t port);
tcp_socket_t *tcp_accept(uint16_t port);
int tcp_accept_pending(uint16_t port);
int tcp_connect(tcp_socket_t *sock, ipv4_addr_t dest, uint16_t port, uint64_t timeout_ms);
int tcp_connect_start(tcp_socket_t *sock, ipv4_addr_t dest, uint16_t port);
int tcp_send(tcp_socket_t *sock, uint8_t *data, uint64_t len);
int tcp_send_mode(tcp_socket_t *sock, uint8_t *data, uint64_t len,
                  int nonblocking, uint64_t timeout_ticks);
int tcp_can_send(const tcp_socket_t *sock);
int tcp_receive_closed(const tcp_socket_t *sock);
int tcp_shutdown_write(tcp_socket_t *sock);
int tcp_recv(tcp_socket_t *sock, uint8_t *buffer, uint64_t len, uint64_t timeout_ms, int peek);
int tcp_disconnect(tcp_socket_t *sock, uint64_t timeout_ms);

#endif
