#include <string.h>

#include <lebirun/drivers/net/dhcp.h>
#include <lebirun/drivers/net/dns.h>
#include <lebirun/drivers/net/ipv4.h>
#include <lebirun/drivers/net/ipv6.h>
#include <lebirun/drivers/net/udp.h>
#include <lebirun/smp.h>
#include <lebirun/task.h>

#include "host.h"

enum { SOURCE_PORT = 12345, LISTEN_PORT = 23456 };

static uint8_t payload[] = "data!";
static _Alignas(2) uint8_t datagram[ETH_MTU];
static uint64_t datagram_length;
static ipv4_addr_t sent_v4;
static ipv6_addr_t sent_v6;
static uint8_t sent_ttl;
static unsigned received;
static unsigned dhcp_messages;
static unsigned dns6_messages;
static uint32_t source_v4;
static ipv6_addr_t source_v6;
static uint16_t source_port;

static void record_datagram(uint8_t protocol, const uint8_t *data, uint64_t length)
{
    assert(protocol == IP_PROTO_UDP && length <= sizeof(datagram));
    memcpy(datagram, data, length);
    datagram_length = length;
}

uint64_t pit_ms_to_ticks(uint64_t ms)
{
    return ms;
}

uint64_t timekeeping_realtime_ns(void)
{
    return 1000000000;
}

int __wrap_ipv4_send_frame(netif_t *netif, ipv4_addr_t dest, uint8_t protocol,
                           uint8_t *frame, uint64_t length, uint8_t ttl)
{
    assert(netif);
    sent_v4 = dest;
    sent_ttl = ttl;
    record_datagram(protocol, frame + IPV4_TX_HEADROOM, length);
    return 17;
}

int __wrap_ipv6_send(netif_t *netif, ipv6_addr_t dest, uint8_t protocol,
                     uint8_t *data, uint64_t length)
{
    assert(netif);
    sent_v6 = dest;
    record_datagram(protocol, data, length);
    return 19;
}

static void check_payload(const uint8_t *data, uint64_t length)
{
    assert(length == sizeof(payload) && memcmp(data, payload, length) == 0);
}

void dhcp_receive(netif_t *netif, uint8_t *data, uint64_t length)
{
    assert(netif);
    check_payload(data, length);
    dhcp_messages++;
}

void dns_receive(netif_t *netif, ipv4_addr_t src, uint16_t port, uint8_t *data, uint64_t length)
{
    (void)netif;
    (void)src;
    (void)port;
    (void)data;
    (void)length;
    assert(0);
}

void dns_receive6(netif_t *netif, const ipv6_addr_t *src, uint16_t port,
                  uint8_t *data, uint64_t length)
{
    assert(netif && src && port == DNS_PORT);
    check_payload(data, length);
    dns6_messages++;
}

void descriptor_ready_notify_irq(void)
{
    assert(0);
}

void smp_tlb_flush_poll(void)
{
}

static int port_active(uint16_t port)
{
    return port == LISTEN_PORT;
}

static void receive4(uint16_t local_port, uint32_t source, uint16_t port,
                     const uint8_t *data, uint64_t length)
{
    assert(local_port == LISTEN_PORT);
    check_payload(data, length);
    source_v4 = source;
    source_port = port;
    received++;
}

static void receive6(uint16_t local_port, const ipv6_addr_t *source, uint16_t port,
                     const uint8_t *data, uint64_t length)
{
    assert(local_port == LISTEN_PORT && source);
    check_payload(data, length);
    source_v6 = *source;
    source_port = port;
    received++;
}

static const udp_port_hook_t hook = {port_active, receive4, receive6};

static void check_header(uint16_t from, uint16_t to)
{
    udp_header_t header;

    assert(datagram_length == sizeof(header) + sizeof(payload));
    memcpy(&header, datagram, sizeof(header));
    assert(ntohs(header.src_port) == from && ntohs(header.dest_port) == to);
    assert(ntohs(header.length) == datagram_length && header.checksum != 0);
    check_payload(datagram + sizeof(header), datagram_length - sizeof(header));
}

static void test_udp_ipv4_send_and_deliver(void)
{
    netif_t iface = {.ipv4 = IPV4_ADDR(192, 0, 2, 1)};
    ipv4_addr_t dest = IPV4_ADDR(192, 0, 2, 2);

    udp_init();
    received = 0;
    assert(udp_register_port_hook(&hook) == 0);
    assert(udp_send(&iface, dest, SOURCE_PORT, LISTEN_PORT, payload, sizeof(payload)) == 17);
    assert(ipv4_to_u32(sent_v4) == ipv4_to_u32(dest) && sent_ttl == 64);
    check_header(SOURCE_PORT, LISTEN_PORT);
    assert(ipv4_transport_checksum(iface.ipv4, dest, IP_PROTO_UDP, datagram, datagram_length) == 0);
    udp_receive(&iface, iface.ipv4, dest, datagram, datagram_length);
    assert(received == 1 && source_port == SOURCE_PORT && source_v4 == ipv4_to_u32(iface.ipv4));
    udp_unregister_port_hook(&hook);
}

static void test_udp_ipv4_honors_source_address_and_ttl(void)
{
    netif_t iface = {.ipv4 = IPV4_ADDR(192, 0, 2, 1)};
    ipv4_addr_t src = IPV4_ADDR(198, 51, 100, 1);
    ipv4_addr_t dest = IPV4_ADDR(192, 0, 2, 2);

    assert(udp_send_from(&iface, src, dest, SOURCE_PORT, LISTEN_PORT, payload,
                         sizeof(payload), 32) == 17);
    check_header(SOURCE_PORT, LISTEN_PORT);
    assert(sent_ttl == 32 && ipv4_to_u32(sent_v4) == ipv4_to_u32(dest));
    assert(ipv4_transport_checksum(src, dest, IP_PROTO_UDP, datagram, datagram_length) == 0);
    assert(ipv4_transport_checksum(iface.ipv4, dest, IP_PROTO_UDP, datagram, datagram_length) != 0);
}

static void test_udp_ipv6_send_and_deliver(void)
{
    netif_t iface = {.ipv6 = {{0x20, 1, 0x0d, 0xb8, [15] = 1}}};
    ipv6_addr_t dest = {{0x20, 1, 0x0d, 0xb8, [15] = 2}};

    udp_init();
    received = 0;
    assert(udp_register_port_hook(&hook) == 0);
    assert(udp_send6(&iface, dest, SOURCE_PORT, LISTEN_PORT, payload, sizeof(payload)) == 19);
    assert(memcmp(&sent_v6, &dest, sizeof(dest)) == 0);
    check_header(SOURCE_PORT, LISTEN_PORT);
    assert(ipv6_checksum(&iface.ipv6, &dest, IP_PROTO_UDP, datagram, datagram_length) == 0);
    udp_receive6(&iface, iface.ipv6, dest, datagram, datagram_length);
    assert(received == 1 && source_port == SOURCE_PORT);
    assert(memcmp(&source_v6, &iface.ipv6, sizeof(source_v6)) == 0);
    udp_unregister_port_hook(&hook);
}

static void test_udp_dhcp_delivery(void)
{
    netif_t iface = {.ipv4 = IPV4_ADDR(192, 0, 2, 1)};
    ipv4_addr_t dest = IPV4_ADDR(255, 255, 255, 255);

    dhcp_messages = 0;
    assert(udp_send(&iface, dest, DHCP_SERVER_PORT, DHCP_CLIENT_PORT, payload, sizeof(payload)) == 17);
    udp_receive(&iface, iface.ipv4, dest, datagram, datagram_length);
    assert(dhcp_messages == 1);
}

static void test_udp_ipv6_dns_delivery(void)
{
    netif_t iface = {.ipv6 = {{0x20, 1, 0x0d, 0xb8, [15] = 1}}};
    ipv6_addr_t dest = {{0x20, 1, 0x0d, 0xb8, [15] = 2}};
    udp_header_t *header = (void *)datagram;

    dns6_messages = 0;
    assert(udp_send6(&iface, dest, DNS_PORT, LISTEN_PORT, payload, sizeof(payload)) == 19);
    udp_receive6(&iface, iface.ipv6, dest, datagram, datagram_length);
    assert(dns6_messages == 1);
    header->checksum = 0;
    udp_receive6(&iface, iface.ipv6, dest, datagram, datagram_length);
    assert(dns6_messages == 1);
}

static void test_udp_port_hook_ownership(void)
{
    const udp_port_hook_t other = {0};

    udp_init();
    assert(udp_register_port_hook(NULL) == -1);
    assert(udp_register_port_hook(&hook) == 0);
    assert(udp_register_port_hook(&hook) == 0);
    assert(udp_register_port_hook(&other) == -2);
    udp_unregister_port_hook(&other);
    assert(udp_register_port_hook(&other) == -2);
    udp_unregister_port_hook(&hook);
    assert(udp_register_port_hook(&other) == 0);
    udp_unregister_port_hook(&other);
}

int main(void)
{
    RUN(test_udp_ipv4_send_and_deliver);
    RUN(test_udp_ipv4_honors_source_address_and_ttl);
    RUN(test_udp_ipv6_send_and_deliver);
    RUN(test_udp_dhcp_delivery);
    RUN(test_udp_ipv6_dns_delivery);
    RUN(test_udp_port_hook_ownership);
    return 0;
}
