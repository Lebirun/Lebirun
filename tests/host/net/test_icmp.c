#include <string.h>

#include <lebirun/drivers/net/dns.h>
#include <lebirun/drivers/net/icmp.h>
#include <lebirun/drivers/net/icmpv6.h>
#include <lebirun/drivers/net/ipv4.h>
#include <lebirun/drivers/net/ipv6.h>
#include <lebirun/drivers/net/net.h>
#include <lebirun/drivers/net/netif.h>
#include <lebirun/pit.h>

#include "host.h"

static netif_t iface = {
    .ipv4 = IPV4_ADDR(192, 0, 2, 1),
    .ipv6 = {{0xfe, 0x80, [15] = 1}},
    .mac = {{2, 0, 0, 0, 0, 1}}
};
static ipv4_addr_t dest4;
static ipv6_addr_t dest6;
static ipv6_addr_t advertised_dns;
static unsigned sends;
static unsigned dns_updates;
static uint64_t ticks;
static uint64_t sent_length;
static _Alignas(2) uint8_t sent[64];

int __wrap_ipv4_send(netif_t *netif, ipv4_addr_t dest, uint8_t protocol,
                      uint8_t *data, uint64_t len, uint8_t ttl)
{
    assert(netif == &iface && protocol == IP_PROTO_ICMP && ttl == 64 && len <= sizeof(sent));
    dest4 = dest;
    memcpy(sent, data, len);
    sent_length = len;
    sends++;
    return 0;
}

int __wrap_ipv6_send(netif_t *netif, ipv6_addr_t dest, uint8_t protocol,
                      uint8_t *data, uint64_t len)
{
    assert(netif == &iface && protocol == IP_PROTO_ICMPV6 && len <= sizeof(sent));
    dest6 = dest;
    memcpy(sent, data, len);
    sent_length = len;
    sends++;
    return 0;
}

int dns6_set_servers(const ipv6_addr_t *servers, int count)
{
    assert(count == 1);
    advertised_dns = servers[0];
    dns_updates++;
    return 0;
}

void smp_tlb_flush_poll(void)
{
}

uint64_t pit_get_ticks(void)
{
    return ticks;
}

uint64_t pit_ms_to_ticks(uint64_t ms)
{
    return ms;
}

static void test_icmp_echo_reply_and_rate_limit(void)
{
    ipv4_addr_t peer = IPV4_ADDR(192, 0, 2, 2);
    struct {
        icmp_header_t header;
        uint8_t payload[3];
    } request = {
        .header = {.type = ICMP_ECHO_REQUEST},
        .payload = {0x31, 0x52, 0x73}
    };
    icmp_header_t reply;
    const size_t length = sizeof(request.header) + sizeof(request.payload);

    sends = 0;
    ticks = 100;
    net_tick();
    request.header.identifier = htons(0x1234);
    request.header.sequence = htons(7);
    request.header.checksum = ipv4_checksum((uint8_t *)&request, length);
    icmp_receive(&iface, peer, (uint8_t *)&request, length);
    assert(sends == 1 && sent_length == length && ipv4_eq(dest4, peer));
    memcpy(&reply, sent, sizeof(reply));
    assert(reply.type == ICMP_ECHO_REPLY && reply.code == 0);
    assert(reply.identifier == request.header.identifier && reply.sequence == request.header.sequence);
    assert(memcmp(sent + sizeof(reply), request.payload, sizeof(request.payload)) == 0);
    assert(ipv4_checksum(sent, length) == 0);
    ticks += 9;
    net_tick();
    icmp_receive(&iface, peer, (uint8_t *)&request, length);
    assert(sends == 1);
    ticks++;
    net_tick();
    icmp_receive(&iface, peer, (uint8_t *)&request, length);
    assert(sends == 2);
}

static void test_icmpv6_echo_reply_and_checksum(void)
{
    ipv6_addr_t peer = {{0xfe, 0x80, [15] = 2}};
    uint8_t request[] = {ICMPV6_ECHO_REQUEST, 0, 0, 0, 0x12, 0x34, 0, 7, 0x31, 0x52, 0x73};
    uint16_t checksum;

    sends = 0;
    checksum = ipv6_checksum(&peer, &iface.ipv6, IP_PROTO_ICMPV6, request, sizeof(request));
    memcpy(request + 2, &checksum, sizeof(checksum));
    icmpv6_receive(&iface, &peer, request, sizeof(request), NULL);
    assert(sends == 1 && sent_length == sizeof(request) && ipv6_eq(dest6, peer));
    assert(sent[0] == ICMPV6_ECHO_REPLY && sent[1] == 0);
    assert(memcmp(sent + 4, request + 4, sizeof(request) - 4) == 0);
    memcpy(&checksum, sent + 2, sizeof(checksum));
    memset(sent + 2, 0, sizeof(checksum));
    assert(checksum == ipv6_checksum(&iface.ipv6, &peer, IP_PROTO_ICMPV6, sent, sent_length));
}

static void test_icmpv6_router_advertisement_configures_interface(void)
{
    ipv6_addr_t router = {{0xfe, 0x80, [15] = 3}};
    const ipv6_addr_t expected_address = {{0x20, 1, 0x0d, 0xb8, [11] = 0xff, 0xfe, [15] = 1}};
    const ipv6_addr_t expected_dns = {{0x20, 1, 0x0d, 0xb8, [15] = 0x53}};
    uint8_t advertisement[16 + 32 + 24] = {
        [0] = ICMPV6_ROUTER_ADVERTISEMENT, [7] = 60,
        [16] = 3, 4, 64, 0x40, [32] = 0x20, 1, 0x0d, 0xb8,
        [48] = 25, 3, [55] = 60
    };

    memcpy(advertisement + 56, &expected_dns, sizeof(expected_dns));
    icmpv6_receive(&iface, &router, advertisement, sizeof(advertisement), NULL);
    assert(ipv6_eq(iface.ipv6_gateway, router));
    assert(iface.ipv6_prefix == 64 && ipv6_eq(iface.ipv6, expected_address));
    assert(dns_updates == 1 && ipv6_eq(advertised_dns, expected_dns));
}

int main(void)
{
    RUN(test_icmp_echo_reply_and_rate_limit);
    RUN(test_icmpv6_echo_reply_and_checksum);
    RUN(test_icmpv6_router_advertisement_configures_interface);
    return 0;
}
