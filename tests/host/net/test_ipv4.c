#include <lebirun/drivers/net/ipv4.h>
#include <lebirun/drivers/net/netif.h>

#include "host.h"

static void test_ipv4_header_checksum(void)
{
    _Alignas(2) uint8_t header[] = {
        0x45, 0, 0, 0x54, 0, 0, 0x40, 0, 0x40, 1,
        0, 0, 0xc0, 0xa8, 0, 1, 0xc0, 0xa8, 0, 0xc7
    };
    uint16_t checksum;

    checksum = ntohs(ipv4_checksum(header, sizeof(header)));
    assert(checksum == 0xb890);
    header[10] = (uint8_t)(checksum >> 8);
    header[11] = (uint8_t)checksum;
    assert(ipv4_checksum(header, sizeof(header)) == 0);
}

static void test_transport_checksum_odd_length(void)
{
    _Alignas(2) uint8_t packet[] = {0x04, 0xd2, 0x10, 0xe1, 0, 9, 0, 0, 'a'};

    assert(ntohs(ipv4_transport_checksum(IPV4_ADDR(192, 0, 2, 1),
                 IPV4_ADDR(198, 51, 100, 2), 17, packet, sizeof(packet))) == 0x9cf1);
}

static void test_ipv4_subnet_membership(void)
{
    netif_t iface = {.ipv4 = IPV4_ADDR(192, 0, 2, 17), .netmask = IPV4_ADDR(255, 255, 255, 224)};

    assert(ipv4_is_local(&iface, IPV4_ADDR(192, 0, 2, 30)));
    assert(!ipv4_is_local(&iface, IPV4_ADDR(192, 0, 2, 33)));
    assert(!ipv4_is_local(NULL, IPV4_ADDR(192, 0, 2, 17)));
}

int main(void)
{
    RUN(test_ipv4_header_checksum);
    RUN(test_transport_checksum_odd_length);
    RUN(test_ipv4_subnet_membership);
    return 0;
}
