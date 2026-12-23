#include <string.h>

#include "host.h"
#include "drivers/net/http.c"
#include "syscalls/syscall_net.c"

static size_t checked_bytes;

int syscall_user_range_present(uint64_t address, uint64_t size, int empty_mapped, int fallback_pd)
{
    assert(address && empty_mapped == 0 && fallback_pd == 1);
    checked_bytes += size;
    return 1;
}

void smp_tlb_flush_poll(void)
{
    assert(0);
}

int copy_to_user(void *dest, const void *src, size_t size)
{
    memcpy(dest, src, size);
    return 0;
}

static void test_dns_syscall_copies_requested_number_of_servers(void)
{
    ipv4_addr_t servers[] = {IPV4_ADDR(192, 0, 2, 53), IPV4_ADDR(198, 51, 100, 53)};
    const ipv4_addr_t original = servers[0];
    const ipv6_addr_t server6 = {{0x20, 1, 0x0d, 0xb8, [15] = 0x53}};
    uint32_t result[] = {0, 0x12345678};
    ipv6_addr_t result6;
    int count;

    assert(dns_set_servers(servers, 2) == 0);
    servers[0].octets[3] = 12;
    assert(sys_net_dns_get((uintptr_t)result, (const char *)&count, 1) == 0);
    assert(count == 1 && result[0] == ipv4_to_u32(original) && result[1] == 0x12345678);
    assert(checked_bytes >= sizeof(result[0]) + sizeof(count));
    assert(dns_set_servers(servers, 1) == 0);
    assert(dns_server_count() == 1 && ipv4_eq(dns_server_at(0), servers[0]));
    assert(dns6_set_servers(&server6, 1) == 0);
    assert(sys_net_dns6_get((uintptr_t)&result6, (const char *)&count, 1) == 0);
    assert(count == 1 && ipv6_eq(result6, server6));
}

static void test_tcp_window_accounts_for_wrapped_sequence_and_close(void)
{
    tcp_socket_t socket = {
        .state = TCP_STATE_ESTABLISHED, .send_next = 3, .send_una = UINT32_MAX - 3,
        .cwnd = 8, .send_window = 32
    };

    assert(tcp_can_send(&socket) && !tcp_receive_closed(&socket));
    socket.send_window = 7;
    assert(!tcp_can_send(&socket));
    socket.send_una++;
    assert(tcp_can_send(&socket));
    socket.state = TCP_STATE_CLOSE_WAIT;
    assert(tcp_can_send(&socket) && tcp_receive_closed(&socket));
    socket.state = TCP_STATE_LAST_ACK;
    assert(!tcp_can_send(&socket) && tcp_receive_closed(&socket));
}

static void test_http_chunked_response_and_explicit_port(void)
{
    uint8_t bytes[] = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n"
                      "\r\n3;extension=yes\r\nleb\r\n4\r\nirun\r\n0\r\n\r\n";
    http_response_t response = {0};
    uint16_t port;
    char *host;
    char *path;
    int https;

    assert(http_parse_url("https://example.test:8443/path", &host, &port, &path, &https) == 0);
    assert(https && port == 8443 && strcmp(host, "example.test") == 0 && strcmp(path, "/path") == 0);
    kfree(host);
    kfree(path);
    assert(http_parse_response(bytes, sizeof(bytes) - 1, &response) == 0);
    assert(response.status_code == 200 && response.chunked);
    assert(response.body == bytes + response.raw_headers_len && response.raw_headers == bytes);
    assert(http_dechunk(response.body, response.body_len, &response.body_len) == 0);
    assert(response.body_len == 7 && memcmp(response.body, "lebirun", 7) == 0);
}

int main(void)
{
    RUN(test_dns_syscall_copies_requested_number_of_servers);
    RUN(test_tcp_window_accounts_for_wrapped_sequence_and_close);
    RUN(test_http_chunked_response_and_explicit_port);
    return 0;
}
