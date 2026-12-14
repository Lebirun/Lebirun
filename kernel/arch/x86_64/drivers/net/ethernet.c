#include <lebirun/drivers/net/ethernet.h>
#include <lebirun/drivers/net/arp.h>
#include <lebirun/drivers/net/ipv4.h>
#include <lebirun/drivers/net/ipv6.h>
#include <lebirun/mem_map.h>
#include <string.h>

int eth_send_frame(netif_t *netif, mac_addr_t dest, uint16_t ethertype,
                   uint8_t *frame, uint64_t len) {
    eth_header_t *eth;

    if (!netif || !netif->send || !frame ||
        len < ETH_HEADER_LEN || len > ETH_HEADER_LEN + ETH_MTU) return -1;
    eth = (eth_header_t *)frame;
    memcpy(&eth->dest, &dest, ETH_ALEN);
    memcpy(&eth->src, &netif->mac, ETH_ALEN);
    eth->ethertype = htons(ethertype);
    return netif->send(netif, frame, len);
}

int eth_send(netif_t *netif, mac_addr_t dest, uint16_t ethertype,
             uint8_t *data, uint64_t len) {
    uint8_t *frame;
    int result;

    if (!netif || !netif->send || (!data && len) || len > ETH_MTU) return -1;
    frame = kmalloc(ETH_HEADER_LEN + len);
    if (!frame) return -1;
    if (len) memcpy(frame + ETH_HEADER_LEN, data, len);
    result = eth_send_frame(netif, dest, ethertype, frame, ETH_HEADER_LEN + len);
    kfree(frame);
    return result;
}

void eth_receive(netif_t *netif, uint8_t *frame, uint64_t len) {
    eth_header_t *eth;
    uint16_t ethertype;
    uint8_t *payload;
    uint64_t payload_len;

    if (!netif || !frame || len < ETH_HEADER_LEN) return;

    eth = (eth_header_t *)frame;
    ethertype = ntohs(eth->ethertype);
    payload = frame + ETH_HEADER_LEN;
    payload_len = len - ETH_HEADER_LEN;

    switch (ethertype) {
        case ETH_TYPE_ARP:
            if (payload_len >= sizeof(arp_packet_t)) {
                arp_receive(netif, (arp_packet_t *)payload);
            }
            break;

        case ETH_TYPE_IPV4:
            ipv4_receive(netif, payload, payload_len);
            break;

        case ETH_TYPE_IPV6:
            ipv6_receive(netif, payload, payload_len, &eth->src);
            break;

        default:
            break;
    }
}
