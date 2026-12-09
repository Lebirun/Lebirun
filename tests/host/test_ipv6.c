#include <string.h>

#include <lebirun/drivers/net/ipv6.h>

#include "host.h"

static void test_ipv6_link_local_from_mac(void)
{
    const mac_addr_t mac = {{0x00, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e}};
    const ipv6_addr_t expected = {{0xfe, 0x80, 0, 0, 0, 0, 0, 0,
                                   0x02, 0x1a, 0x2b, 0xff, 0xfe, 0x3c, 0x4d, 0x5e}};
    ipv6_addr_t address;

    ipv6_create_link_local(mac, &address);
    assert(memcmp(address.octets, expected.octets, sizeof(address.octets)) == 0);
}

static void test_ipv6_odd_payload_checksum(void)
{
    _Alignas(2) ipv6_addr_t source = {{0x20, 1, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};
    _Alignas(2) ipv6_addr_t destination = {{0x20, 1, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2}};
    _Alignas(2) uint8_t packet[] = {0x04, 0xd2, 0x10, 0xe1, 0, 9, 0, 0, 'a'};
    uint16_t checksum;

    checksum = ntohs(ipv6_checksum(&source, &destination, 17, packet, sizeof(packet)));
    assert(checksum == 0x2db4);
    packet[6] = (uint8_t)(checksum >> 8);
    packet[7] = (uint8_t)checksum;
    assert(ipv6_checksum(&source, &destination, 17, packet, sizeof(packet)) == 0);
}

int main(void)
{
    RUN(test_ipv6_link_local_from_mac);
    RUN(test_ipv6_odd_payload_checksum);
    return 0;
}
