#include <lebirun/drivers/net/netif.h>
#include <lebirun/drivers/net/ipv6.h>
#include <lebirun/mem_map.h>
#include <lebirun/tty.h>
#include <string.h>

static netif_t *netif_list = NULL;
static netif_t *netif_default = NULL;
static uint32_t netif_next_index = 1;

void KERNEL_INIT netif_init(void) {
    netif_list = NULL;
    netif_default = NULL;
    netif_next_index = 1;
}

void netif_loopback_init(void) {
    netif_t *lo;

    if (netif_find("lo")) return;
    lo = netif_alloc();
    if (!lo) return;
    memcpy(lo->name, "lo", 3);
    lo->ipv4 = IPV4_ADDR(127, 0, 0, 1);
    lo->netmask = IPV4_ADDR(255, 0, 0, 0);
    lo->ipv6.octets[15] = 1;
    lo->ipv6_prefix = 128;
    lo->mtu = 65536;
    lo->link_up = 1;
    lo->loopback = 1;
    netif_register(lo);
    if (!netif_default) netif_default = lo;
}

netif_t *netif_alloc(void) {
    netif_t *netif = (netif_t *)kmalloc(sizeof(netif_t));
    if (!netif) return NULL;

    memset(netif, 0, sizeof(netif_t));
    netif->mtu = ETH_MTU;
    return netif;
}

void netif_register(netif_t *netif) {
    if (!netif) return;

    netif->index = netif_next_index++;
    netif->next = netif_list;
    netif_list = netif;
}

netif_t *netif_get_default(void) {
    return netif_default;
}

netif_t *netif_find(const char *name) {
    netif_t *netif;
    int i;

    if (!name) return NULL;

    netif = netif_list;
    while (netif) {
        i = 0;
        while (i < 16 && name[i] && netif->name[i] == name[i]) i++;
        if (i == 16 || (name[i] == '\0' && netif->name[i] == '\0'))
            return netif;
        netif = netif->next;
    }
    return NULL;
}

netif_t *netif_find_index(uint32_t index) {
    netif_t *netif;

    for (netif = netif_list; netif; netif = netif->next) {
        if (netif->index == index) return netif;
    }
    return NULL;
}

netif_t *netif_find_ipv4(ipv4_addr_t address) {
    netif_t *netif;

    for (netif = netif_list; netif; netif = netif->next) {
        if (ipv4_eq(netif->ipv4, address) || (netif->loopback && address.octets[0] == 127))
            return netif;
    }
    return NULL;
}

netif_t *netif_find_ipv6(ipv6_addr_t address, uint32_t scope) {
    netif_t *netif;
    ipv6_addr_t local;

    for (netif = netif_list; netif; netif = netif->next) {
        if (scope && netif->index != scope) continue;
        if (ipv6_eq(netif->ipv6, address)) return netif;
        if (netif->loopback) continue;
        ipv6_create_link_local(netif->mac, &local);
        if (ipv6_eq(local, address)) return netif;
    }
    return NULL;
}

void netif_set_default(netif_t *netif) {
    netif_default = netif;
}

void netif_set_ipv4(netif_t *netif, ipv4_addr_t ip, ipv4_addr_t netmask, ipv4_addr_t gateway) {
    if (!netif) return;

    netif->ipv4 = ip;
    netif->netmask = netmask;
    netif->gateway = gateway;
}

void netif_set_dns(netif_t *netif, ipv4_addr_t dns1, ipv4_addr_t dns2) {
    if (!netif) return;

    netif->dns_server = dns1;
    netif->dns_server2 = dns2;
}

void netif_set_ipv6(netif_t *netif, ipv6_addr_t ip, uint8_t prefix, ipv6_addr_t gateway) {
    if (!netif) return;

    netif->ipv6 = ip;
    netif->ipv6_prefix = prefix;
    ipv6_update_gateway(netif, gateway, 0, 0);
}

int netif_send(netif_t *netif, uint8_t *data, uint64_t len) {
    if (!netif || !netif->send) return -1;
    return netif->send(netif, data, len);
}

void netif_poll_all(void) {
    netif_t *netif = netif_list;
    while (netif) {
        if (netif->poll) {
            netif->poll(netif);
        }
        netif = netif->next;
    }
}

int netif_poll_budget(int budget) {
    netif_t *netif = netif_list;
    int done = 0;
    if (budget <= 0) return 0;
    while (netif && done < budget) {
        if (netif->poll) {
            netif->poll(netif);
            done++;
        }
        netif = netif->next;
    }
    return done;
}

void netif_print_info(netif_t *netif) {
    if (!netif) return;

    printf("Interface: %s\n", netif->name);
    printf("  MAC: %02X:%02X:%02X:%02X:%02X:%02X\n",
           netif->mac.addr[0], netif->mac.addr[1], netif->mac.addr[2],
           netif->mac.addr[3], netif->mac.addr[4], netif->mac.addr[5]);
    printf("  IPv4: %u.%u.%u.%u\n",
           netif->ipv4.octets[0], netif->ipv4.octets[1],
           netif->ipv4.octets[2], netif->ipv4.octets[3]);
    printf("  Netmask: %u.%u.%u.%u\n",
           netif->netmask.octets[0], netif->netmask.octets[1],
           netif->netmask.octets[2], netif->netmask.octets[3]);
    printf("  Gateway: %u.%u.%u.%u\n",
           netif->gateway.octets[0], netif->gateway.octets[1],
           netif->gateway.octets[2], netif->gateway.octets[3]);
    printf("  DNS: %u.%u.%u.%u\n",
           netif->dns_server.octets[0], netif->dns_server.octets[1],
           netif->dns_server.octets[2], netif->dns_server.octets[3]);
    printf("  MTU: %u\n", netif->mtu);
    printf("  Link: %s\n", netif->link_up ? "UP" : "DOWN");
    printf("  DHCP: %s\n", netif->dhcp_configured ? "Yes" : "No");
}
