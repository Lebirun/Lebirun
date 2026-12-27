#include <stddef.h>
#include <string.h>

#include <lebirun/drivers/net/dhcp.h>
#include <lebirun/drivers/net/dns.h>
#include <lebirun/drivers/net/net.h>
#include <lebirun/drivers/net/netif.h>
#include <lebirun/drivers/net/udp.h>
#include <lebirun/pit.h>

#include "host.h"

static netif_t iface = {.mac = {{2, 0, 0, 0, 0, 1}}};
static dhcp_packet_t sent;
static ipv4_addr_t sent_source;
static ipv4_addr_t sent_dest;
static unsigned sends;
static uint64_t ticks;
static ipv4_addr_t dns_servers[2];

uint64_t pit_get_ticks(void)
{
    return ticks;
}

uint64_t pit_get_frequency(void)
{
    return 1000;
}

int udp_send_from(netif_t *netif, ipv4_addr_t source, ipv4_addr_t dest,
                  uint16_t src_port, uint16_t dst_port, uint8_t *data,
                  uint64_t length, uint8_t ttl)
{
    assert(netif == &iface && length == sizeof(sent) && ttl == 64);
    assert(src_port == DHCP_CLIENT_PORT && dst_port == DHCP_SERVER_PORT);
    memcpy(&sent, data, length);
    sent_source = source;
    sent_dest = dest;
    sends++;
    return 0;
}

int dns_set_servers(const ipv4_addr_t *servers, int count)
{
    assert(count == 2);
    memcpy(dns_servers, servers, sizeof(dns_servers));
    return 0;
}

static void test_dhcp_lease_and_unicast_renewal(void)
{
    const ipv4_addr_t address = IPV4_ADDR(192, 0, 2, 80);
    const ipv4_addr_t server = IPV4_ADDR(192, 0, 2, 1);
    const ipv4_addr_t mask = IPV4_ADDR(255, 255, 255, 0);
    const uint8_t options[] = {
        DHCP_OPT_MSG_TYPE, 1, DHCP_MSG_OFFER,
        DHCP_OPT_SUBNET, 4, 255, 255, 255, 0,
        DHCP_OPT_ROUTER, 4, 192, 0, 2, 1,
        DHCP_OPT_DNS, 8, 192, 0, 2, 53, 192, 0, 2, 54,
        DHCP_OPT_LEASE_TIME, 4, 0, 0, 0, 120,
        DHCP_OPT_END
    };
    dhcp_packet_t reply = {.op = DHCP_OP_REPLY};
    const uint64_t length = offsetof(dhcp_packet_t, options) + sizeof(options);

    dhcp_init(&iface);
    dhcp_start(&iface);
    assert(dhcp_is_negotiating() && sends == 1);
    assert(sent.op == DHCP_OP_REQUEST && ntohl(sent.magic) == DHCP_MAGIC);
    assert(memcmp(sent.chaddr, iface.mac.addr, ETH_ALEN) == 0);
    assert(sent.options[0] == DHCP_OPT_MSG_TYPE && sent.options[2] == DHCP_MSG_DISCOVER);
    assert(ipv4_eq(sent_source, IPV4_ZERO) && ipv4_eq(sent_dest, IPV4_BROADCAST));

    reply.xid = sent.xid;
    reply.magic = sent.magic;
    reply.yiaddr = address;
    reply.siaddr = server;
    memcpy(reply.options, options, sizeof(options));
    dhcp_receive(&iface, (uint8_t *)&reply, length);
    assert(dhcp_is_negotiating() && sends == 2 && sent.xid == reply.xid);
    assert(sent.options[0] == DHCP_OPT_MSG_TYPE && sent.options[2] == DHCP_MSG_REQUEST);
    assert(sent.options[3] == DHCP_OPT_REQUESTED_IP && sent.options[4] == 4);
    assert(memcmp(sent.options + 5, address.octets, 4) == 0);
    assert(!iface.dhcp_configured);

    reply.options[2] = DHCP_MSG_ACK;
    dhcp_receive(&iface, (uint8_t *)&reply, length);
    assert(sends == 2 && dhcp_is_bound(&iface) && !dhcp_is_negotiating());
    assert(iface.dhcp_configured && ipv4_eq(iface.ipv4, address));
    assert(ipv4_eq(iface.netmask, mask) && ipv4_eq(iface.gateway, server));
    assert(ipv4_eq(dns_servers[0], IPV4_ADDR(192, 0, 2, 53)));
    assert(ipv4_eq(dns_servers[1], IPV4_ADDR(192, 0, 2, 54)));

    ticks = 59000;
    net_tick();
    dhcp_tick();
    assert(dhcp_is_bound(&iface) && sends == 2);
    ticks = 61000;
    net_tick();
    dhcp_tick();
    assert(!dhcp_is_bound(&iface) && sends == 3);
    assert(sent.options[2] == DHCP_MSG_REQUEST && ipv4_eq(sent.ciaddr, address));
    assert(ipv4_eq(sent_source, address) && ipv4_eq(sent_dest, server));
    reply.xid = sent.xid;
    dhcp_receive(&iface, (uint8_t *)&reply, length);
    assert(dhcp_is_bound(&iface) && sends == 3);
    dhcp_stop(&iface);
    assert(!dhcp_is_bound(&iface) && !dhcp_is_negotiating());
}

int main(void)
{
    RUN(test_dhcp_lease_and_unicast_renewal);
    return 0;
}
