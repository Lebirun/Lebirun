#include <string.h>

#include <lebirun/drivers/net/arp.h>
#include <lebirun/drivers/net/ethernet.h>
#include <lebirun/drivers/net/ipv4.h>
#include <lebirun/drivers/net/ipv6.h>
#include <lebirun/drivers/net/net.h>
#include <lebirun/drivers/net/netif.h>
#include <lebirun/mem_map.h>

#include "host.h"

struct link_fixture {
    unsigned polls;
    unsigned sends;
    uint64_t length;
    uint8_t frame[ETH_HEADER_LEN + ETH_MTU];
};

static uint16_t received_type;
static uint64_t received_length;
static netif_t *received_iface;
static uint8_t *received_payload;
static mac_addr_t received_source;
static uint64_t ticks;

static int record_poll(netif_t *netif)
{
    struct link_fixture *fixture = netif->driver_data;

    fixture->polls++;
    return 0;
}

static int record_send(netif_t *netif, uint8_t *data, uint64_t length)
{
    struct link_fixture *fixture = netif->driver_data;

    assert(length <= sizeof(fixture->frame));
    memcpy(fixture->frame, data, length);
    fixture->length = length;
    fixture->sends++;
    return 17;
}

uint64_t pit_get_ticks(void)
{
    return ticks;
}

void ipv4_receive(netif_t *netif, uint8_t *packet, uint64_t length)
{
    received_iface = netif;
    received_type = ETH_TYPE_IPV4;
    received_payload = packet;
    received_length = length;
}

void ipv6_receive(netif_t *netif, uint8_t *packet, uint64_t length, mac_addr_t *source)
{
    received_iface = netif;
    received_type = ETH_TYPE_IPV6;
    received_payload = packet;
    received_length = length;
    received_source = *source;
}

static void test_network_interface_registration(void)
{
    ipv4_addr_t loopback_address = IPV4_ADDR(127, 0, 0, 1);
    netif_t *loopback;
    netif_t *iface;

    netif_init();
    assert(netif_get_default() == NULL);
    iface = netif_alloc();
    assert(iface && iface->mtu == ETH_MTU && !iface->link_up && !iface->poll);
    memcpy(iface->name, "eth0", 5);
    netif_register(iface);
    netif_set_default(iface);
    netif_loopback_init();
    loopback = netif_find("lo");
    assert(loopback && loopback->next == iface && loopback->loopback && loopback->link_up);
    assert(memcmp(&loopback->ipv4, &loopback_address, sizeof(loopback_address)) == 0);
    assert(netif_find("eth0") == iface && netif_find("eth1") == NULL);
    assert(netif_get_default() == iface);

    netif_loopback_init();
    assert(netif_find("lo") == loopback && loopback->next == iface);
    netif_init();
    kfree(loopback);
    kfree(iface);
}

static void test_network_interface_poll_budget(void)
{
    struct link_fixture first = {0};
    struct link_fixture second = {0};
    netif_t tail = {.driver_data = &second, .poll = record_poll};
    netif_t skipped = {0};
    netif_t head = {.driver_data = &first, .poll = record_poll};

    netif_init();
    netif_register(&tail);
    netif_register(&skipped);
    netif_register(&head);
    assert(netif_poll_budget(0) == 0 && first.polls == 0 && second.polls == 0);
    assert(netif_poll_budget(1) == 1 && first.polls == 1 && second.polls == 0);
    assert(netif_poll_budget(3) == 2 && first.polls == 2 && second.polls == 1);
    net_poll();
    assert(first.polls == 3 && second.polls == 2);
    netif_init();
}

static void test_ethernet_transmit_header_and_payload(void)
{
    struct link_fixture fixture = {0};
    netif_t iface = {.mac = {{2, 0, 0, 0, 0, 1}}, .send = record_send, .driver_data = &fixture};
    mac_addr_t dest = {{2, 0, 0, 0, 0, 2}};
    uint8_t header[] = {2, 0, 0, 0, 0, 2, 2, 0, 0, 0, 0, 1, 0x86, 0xdd};
    uint8_t payload[ETH_MTU] = {[0] = 0x60, [ETH_MTU - 1] = 0x42};

    assert(eth_send(&iface, dest, ETH_TYPE_IPV6, payload, sizeof(payload)) == 17);
    assert(fixture.sends == 1 && fixture.length == ETH_HEADER_LEN + sizeof(payload));
    assert(memcmp(fixture.frame, header, sizeof(header)) == 0);
    assert(memcmp(fixture.frame + ETH_HEADER_LEN, payload, sizeof(payload)) == 0);
    assert(eth_send(&iface, dest, ETH_TYPE_IPV6, NULL, 0) == 17);
    assert(fixture.sends == 2 && fixture.length == ETH_HEADER_LEN);
    assert(eth_send(&iface, dest, ETH_TYPE_IPV6, payload, sizeof(payload) + 1) == -1);
    assert(eth_send_frame(&iface, dest, ETH_TYPE_IPV6, fixture.frame, ETH_HEADER_LEN - 1) == -1);
    assert(fixture.sends == 2);
    assert(netif_send(&iface, payload, sizeof(payload)) == 17 && fixture.sends == 3);
    assert(netif_send(NULL, payload, sizeof(payload)) == -1);
}

static void test_ethernet_dispatch_by_type(void)
{
    struct {
        eth_header_t header;
        uint8_t payload[sizeof(ipv6_header_t)];
    } frame = {.header = {.src = {{2, 0, 0, 0, 0, 1}}}};
    netif_t iface = {0};

    received_type = 0;
    frame.header.ethertype = htons(ETH_TYPE_IPV4);
    eth_receive(&iface, (uint8_t *)&frame, ETH_HEADER_LEN + sizeof(ipv4_header_t));
    assert(received_type == ETH_TYPE_IPV4 && received_length == sizeof(ipv4_header_t));
    assert(received_iface == &iface && received_payload == frame.payload);

    frame.header.ethertype = htons(ETH_TYPE_IPV6);
    eth_receive(&iface, (uint8_t *)&frame, sizeof(frame));
    assert(received_type == ETH_TYPE_IPV6 && received_length == sizeof(ipv6_header_t));
    assert(received_iface == &iface && received_payload == frame.payload);
    assert(memcmp(&received_source, &frame.header.src, sizeof(received_source)) == 0);

    received_type = 0;
    frame.header.ethertype = htons(0x88b5);
    eth_receive(&iface, (uint8_t *)&frame, sizeof(frame));
    assert(received_type == 0);
}

static void test_arp_request_and_ethernet_reply(void)
{
    struct link_fixture fixture = {0};
    netif_t iface = {
        .ipv4 = IPV4_ADDR(192, 0, 2, 1), .mac = {{2, 0, 0, 0, 0, 1}},
        .send = record_send, .driver_data = &fixture
    };
    struct {
        eth_header_t header;
        arp_packet_t packet;
    } frame = {
        .header = {.src = {{2, 0, 0, 0, 0, 2}}},
        .packet = {
            .hw_len = ETH_ALEN, .proto_len = 4,
            .sender_ip = IPV4_ADDR(192, 0, 2, 2), .sender_mac = {{2, 0, 0, 0, 0, 2}},
            .target_ip = IPV4_ADDR(192, 0, 2, 1)
        }
    };
    eth_header_t reply_header;
    arp_packet_t reply;
    mac_addr_t learned;

    frame.header.ethertype = htons(ETH_TYPE_ARP);
    frame.header.dest = MAC_BROADCAST;
    frame.packet.hw_type = htons(ARP_HW_ETHER);
    frame.packet.proto_type = htons(ETH_TYPE_IPV4);
    frame.packet.opcode = htons(ARP_OP_REQUEST);
    eth_receive(&iface, (uint8_t *)&frame, ETH_HEADER_LEN + sizeof(frame.packet) - 1);
    assert(!fixture.sends && arp_lookup(frame.packet.sender_ip, NULL) == -1);
    eth_receive(&iface, (uint8_t *)&frame, ETH_HEADER_LEN + sizeof(frame.packet));
    assert(fixture.sends == 1 && fixture.length == ETH_HEADER_LEN + sizeof(reply));
    memcpy(&reply_header, fixture.frame, sizeof(reply_header));
    memcpy(&reply, fixture.frame + ETH_HEADER_LEN, sizeof(reply));
    assert(ntohs(reply_header.ethertype) == ETH_TYPE_ARP);
    assert(memcmp(&reply_header.dest, &frame.header.src, ETH_ALEN) == 0);
    assert(ntohs(reply.opcode) == ARP_OP_REPLY);
    assert(ipv4_eq(reply.sender_ip, iface.ipv4) && ipv4_eq(reply.target_ip, frame.packet.sender_ip));
    assert(memcmp(&reply.sender_mac, &iface.mac, ETH_ALEN) == 0);
    assert(memcmp(&reply.target_mac, &frame.packet.sender_mac, ETH_ALEN) == 0);
    assert(arp_lookup(frame.packet.sender_ip, &learned) == 0);
    assert(memcmp(&learned, &frame.packet.sender_mac, ETH_ALEN) == 0);

    arp_request(&iface, frame.packet.sender_ip);
    assert(fixture.sends == 2 && fixture.length == ETH_HEADER_LEN + sizeof(reply));
    memcpy(&reply_header, fixture.frame, sizeof(reply_header));
    memcpy(&reply, fixture.frame + ETH_HEADER_LEN, sizeof(reply));
    assert(memcmp(&reply_header.dest, &frame.header.dest, ETH_ALEN) == 0);
    assert(ntohs(reply.opcode) == ARP_OP_REQUEST && ipv4_eq(reply.target_ip, frame.packet.sender_ip));
}

static void test_arp_cache_growth_and_expiry(void)
{
    ipv4_addr_t ip = IPV4_ADDR(198, 51, 100, 0);
    mac_addr_t mac = {{2, 0, 0, 0, 1, 0}};
    mac_addr_t found;
    unsigned i;

    ticks = 1;
    net_tick();
    for (i = 1; i <= 12; i++) {
        ip.octets[3] = mac.addr[5] = i;
        arp_add_entry(ip, mac);
    }
    ticks = ARP_ENTRY_TIMEOUT;
    net_tick();
    for (i = 1; i <= 12; i++) {
        ip.octets[3] = mac.addr[5] = i;
        assert(arp_lookup(ip, &found) == 0 && memcmp(&found, &mac, ETH_ALEN) == 0);
    }
    mac.addr[5] = 99;
    arp_add_entry(ip, mac);
    ticks++;
    net_tick();
    assert(arp_lookup(ip, &found) == 0 && memcmp(&found, &mac, ETH_ALEN) == 0);
    ip.octets[3] = 1;
    assert(arp_lookup(ip, NULL) == -1);
}

int main(void)
{
    RUN(test_network_interface_registration);
    RUN(test_network_interface_poll_budget);
    RUN(test_ethernet_transmit_header_and_payload);
    RUN(test_ethernet_dispatch_by_type);
    arp_init();
    RUN(test_arp_request_and_ethernet_reply);
    RUN(test_arp_cache_growth_and_expiry);
    return 0;
}
