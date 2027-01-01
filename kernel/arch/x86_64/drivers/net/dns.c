#include <lebirun/drivers/net/dns.h>
#include <lebirun/drivers/net/udp.h>
#include <lebirun/drivers/net/ipv6.h>
#include <lebirun/drivers/net/net.h>
#include <lebirun/mem_map.h>
#include <lebirun/tty.h>
#include <lebirun/pit.h>
#include <lebirun/task.h>
#include <lebirun/mutex.h>
#include <lebirun/spinlock.h>
#include <string.h>

static ipv4_addr_t *g_dns_servers;
static int g_dns_server_count;
static int g_dns_servers_dynamic;
static ipv6_addr_t *g_dns6_servers;
static int g_dns6_server_count;
static spinlock_t dns_servers_lock = {0};
static dns_cache_entry_t *dns_cache = NULL;
static int dns_cache_capacity = 0;
#define DNS_CACHE_INIT 1
static uint16_t dns_id_counter = 1;

static ipv4_addr_t pending_result;
static ipv6_addr_t pending_result6;
static uint8_t pending_resolved;
static uint16_t pending_id;
static uint16_t pending_qtype;
static uint32_t pending_ttl;
static char *pending_cname;
static uint8_t pending_cname_set;
static mutex_t dns_resolve_lock;

static int dns_ensure_cache(void) {
    if (dns_cache)
        return 0;

    dns_cache_capacity = DNS_CACHE_INIT;
    dns_cache = (dns_cache_entry_t *)kmalloc(dns_cache_capacity * sizeof(dns_cache_entry_t));
    if (!dns_cache) {
        dns_cache_capacity = 0;
        return -1;
    }
    memset(dns_cache, 0, dns_cache_capacity * sizeof(dns_cache_entry_t));
    return 0;
}

static int dns_grow_cache(void) {
    dns_cache_entry_t *new_cache;
    int new_capacity;

    new_cache = krealloc_grow_array(dns_cache, dns_cache_capacity,
                                    &new_capacity, DNS_CACHE_INIT,
                                    sizeof(*new_cache));
    if (!new_cache) return -1;
    dns_cache = new_cache;
    dns_cache_capacity = new_capacity;
    return 0;
}

void KERNEL_INIT dns_init(void) {
    dns_cache = NULL;
    dns_cache_capacity = 0;
    g_dns_servers = NULL;
    g_dns_server_count = 0;
    g_dns_servers_dynamic = 0;
    g_dns6_servers = NULL;
    g_dns6_server_count = 0;
    dns_id_counter = 1;
    mutex_init(&dns_resolve_lock);
    pending_cname = NULL;
    pending_resolved = 0;
    pending_qtype = DNS_TYPE_A;
}

static uint64_t dns_servers_lock_irqsave(void) {
    uint64_t f;
    __asm__ volatile ("pushf; pop %0; cli" : "=r"(f) :: "memory");
    spin_lock(&dns_servers_lock);
    return f;
}

static void dns_servers_unlock_irqrestore(uint64_t f) {
    spin_unlock(&dns_servers_lock);
    if (f & (1 << 9)) __asm__ volatile ("sti" ::: "memory");
}

int dns_server_count(void) {
    int n;
    uint64_t f;

    f = dns_servers_lock_irqsave();
    n = g_dns_servers ? g_dns_server_count : 0;
    dns_servers_unlock_irqrestore(f);
    return n;
}

ipv4_addr_t dns_server_at(int index) {
    ipv4_addr_t s;
    uint64_t f;

    s = IPV4_ZERO;
    f = dns_servers_lock_irqsave();
    if (g_dns_servers && index >= 0 && index < g_dns_server_count)
        s = g_dns_servers[index];
    dns_servers_unlock_irqrestore(f);
    return s;
}

static int dns_is_server(ipv4_addr_t addr) {
    int found;
    int i;
    uint64_t f;

    found = 0;
    f = dns_servers_lock_irqsave();
    if (g_dns_servers) {
        for (i = 0; i < g_dns_server_count; i++) {
            if (ipv4_eq(addr, g_dns_servers[i])) {
                found = 1;
                break;
            }
        }
    }
    dns_servers_unlock_irqrestore(f);
    return found;
}

int dns_set_servers(const ipv4_addr_t *servers, int count) {
    ipv4_addr_t *list;
    ipv4_addr_t *old;
    int old_dynamic;
    uint64_t f;
    int i;

    if (count < 0 || (count && !servers)) return -1;
    if ((uint64_t)count > SIZE_MAX / sizeof(*list)) return -1;
    list = count ? (ipv4_addr_t *)kmalloc((uint64_t)count * sizeof(*list)) : NULL;
    if (count && !list) return -1;
    for (i = 0; i < count; i++) list[i] = servers[i];
    f = dns_servers_lock_irqsave();
    old = g_dns_servers;
    old_dynamic = g_dns_servers_dynamic;
    g_dns_servers = list;
    g_dns_server_count = count;
    g_dns_servers_dynamic = list != NULL;
    dns_servers_unlock_irqrestore(f);
    if (old_dynamic && old) kfree(old);
    return 0;
}

int dns6_server_count(void) {
    int n;
    uint64_t f;

    f = dns_servers_lock_irqsave();
    n = g_dns6_servers ? g_dns6_server_count : 0;
    dns_servers_unlock_irqrestore(f);
    return n;
}

ipv6_addr_t dns6_server_at(int index) {
    ipv6_addr_t s;
    uint64_t f;
    int i;

    for (i = 0; i < 16; i++) s.octets[i] = 0;
    f = dns_servers_lock_irqsave();
    if (g_dns6_servers && index >= 0 && index < g_dns6_server_count)
        s = g_dns6_servers[index];
    dns_servers_unlock_irqrestore(f);
    return s;
}

static int dns6_is_server(const ipv6_addr_t *addr) {
    int found;
    int i;
    uint64_t f;

    found = 0;
    f = dns_servers_lock_irqsave();
    if (g_dns6_servers && addr) {
        for (i = 0; i < g_dns6_server_count; i++) {
            if (ipv6_eq(*addr, g_dns6_servers[i])) {
                found = 1;
                break;
            }
        }
    }
    dns_servers_unlock_irqrestore(f);
    return found;
}

int dns6_set_servers(const ipv6_addr_t *servers, int count) {
    ipv6_addr_t *list;
    ipv6_addr_t *old;
    uint64_t f;
    int i;

    if (!servers || count <= 0) return -1;
    if ((uint64_t)count > SIZE_MAX / sizeof(*list)) return -1;
    list = (ipv6_addr_t *)kmalloc((uint64_t)count * sizeof(*list));
    if (!list) return -1;
    for (i = 0; i < count; i++) list[i] = servers[i];
    f = dns_servers_lock_irqsave();
    old = g_dns6_servers;
    g_dns6_servers = list;
    g_dns6_server_count = count;
    dns_servers_unlock_irqrestore(f);
    if (old) kfree(old);
    return 0;
}

static int dns_cache_lookup(const char *name, ipv4_addr_t *out_ipv4) {
    int i;
    uint64_t age;

    if (!dns_cache)
        return -1;

    for (i = 0; i < dns_cache_capacity; i++) {
        if (dns_cache[i].has_ipv4 && strcmp(dns_cache[i].name, name) == 0) {
            age = net_get_ticks() - dns_cache[i].timestamp;
            if (age < pit_ms_to_ticks(dns_cache[i].ttl * 1000) &&
                age < pit_ms_to_ticks(DNS_CACHE_TTL)) {
                *out_ipv4 = dns_cache[i].ipv4;
                return 0;
            }
            dns_cache[i].has_ipv4 = 0;
        }
    }
    return -1;
}

void dns_cache_add(const char *name, ipv4_addr_t ip, uint64_t ttl) {
    int oldest_idx;
    uint64_t oldest_time;
    uint64_t now;
    int i;
    int len;
    int selected_idx;
    int free_idx;
    int old_capacity;

    if (ttl > DNS_CACHE_TTL / 1000) ttl = DNS_CACHE_TTL / 1000;
    if ((!ttl && !dns_cache) || dns_ensure_cache() < 0) return;

    now = net_get_ticks();
    oldest_idx = 0;
    oldest_time = UINT64_MAX;
    selected_idx = -1;
    free_idx = -1;

    for (i = 0; i < dns_cache_capacity; i++) {
        if (dns_cache[i].has_ipv4 && strcmp(dns_cache[i].name, name) == 0) {
            selected_idx = i;
            break;
        }
        if (!dns_cache[i].has_ipv4 ||
            now - dns_cache[i].timestamp >= pit_ms_to_ticks(dns_cache[i].ttl * 1000)) {
            if (free_idx < 0) free_idx = i;
            continue;
        }
        if (dns_cache[i].timestamp < oldest_time) {
            oldest_time = dns_cache[i].timestamp;
            oldest_idx = i;
        }
    }

    if (!ttl) {
        if (selected_idx >= 0) dns_cache[selected_idx].has_ipv4 = 0;
        return;
    }
    if (selected_idx < 0) selected_idx = free_idx;
    if (selected_idx < 0) {
        old_capacity = dns_cache_capacity;
        if (dns_grow_cache() == 0)
            selected_idx = old_capacity;
        else
            selected_idx = oldest_idx;
    }

    len = 0;
    while (len < 255 && name[len]) {
        dns_cache[selected_idx].name[len] = name[len];
        len++;
    }
    dns_cache[selected_idx].name[len] = 0;
    dns_cache[selected_idx].ipv4 = ip;
    dns_cache[selected_idx].has_ipv4 = 1;
    dns_cache[selected_idx].timestamp = now;
    dns_cache[selected_idx].ttl = ttl;
}

static int dns_encode_name(const char *name, uint8_t *buffer, int buffer_size) {
    int offset;
    int label_start;
    int i;
    int label_len;
    int j;

    offset = 0;
    label_start = 0;

    if (!name || !buffer || buffer_size < 1) return -1;
    if (!name[0] || (name[0] == '.' && !name[1])) {
        buffer[0] = 0;
        return 1;
    }

    for (i = 0; ; i++) {
        if (name[i] == '.' || name[i] == '\0') {
            label_len = i - label_start;
            if (label_len == 0 || label_len > 63) return -1;
            if (offset + 1 + label_len >= buffer_size ||
                offset + 1 + label_len >= 255) return -1;
            buffer[offset++] = label_len;
            for (j = label_start; j < i; j++) {
                buffer[offset++] = name[j];
            }
            label_start = i + 1;
            if (name[i] == '\0' || !name[i + 1]) break;
        }
        if (i >= 253) return -1;
    }
    buffer[offset++] = 0;
    return offset;
}

static int dns_decode_name(uint8_t *packet, uint64_t packet_len, uint64_t offset, char *name, int max_len) {
    int name_offset;
    uint64_t next_offset;
    uint64_t jump_count;
    uint8_t len;
    uint16_t ptr;
    int i;

    if (!packet || !name || max_len < 1) return -1;
    name[0] = '\0';
    name_offset = 0;
    next_offset = 0;
    jump_count = 0;

    while (offset < packet_len && jump_count < packet_len) {
        len = packet[offset];
        if (len == 0) {
            name[name_offset] = '\0';
            return (int)(next_offset ? next_offset : offset + 1);
        }
        if ((len & 0xC0) == 0xC0) {
            if (offset + 1 >= packet_len) return -1;
            ptr = ((len & 0x3F) << 8) | packet[offset + 1];
            if (!next_offset) next_offset = offset + 2;
            offset = ptr;
            jump_count++;
            continue;
        }
        if (len & 0xC0) return -1;
        offset++;
        if (len > packet_len - offset) return -1;
        if (name_offset > 0) {
            if (name_offset >= max_len - 1) return -1;
            name[name_offset++] = '.';
        }
        if (len >= max_len - name_offset || name_offset + len > 253)
            return -1;
        for (i = 0; i < len; i++) {
            name[name_offset++] = packet[offset++];
        }
    }
    return -1;
}

int dns_resolve(const char *hostname, ipv4_addr_t *out_ipv4) {
    return dns_resolve_timeout(hostname, out_ipv4, 5000);
}

static int dns_resolve_timeout_locked(const char *hostname, ipv4_addr_t *out_ipv4, uint64_t timeout_ms) {
    netif_t *netif;
    uint8_t *query;
    dns_header_t *hdr;
    uint16_t id;
    int name_len;
    int send_result;
    uint8_t *qtype;
    uint64_t query_len;
    uint64_t timeout_ticks;
    uint64_t start;
    uint64_t gen;
    char qname[256];
    int depth;
    int si;
    int sc;
    int sc6;
    ipv4_addr_t srv;
    ipv6_addr_t srv6;
    int qn;

    if (!hostname || !out_ipv4) return -1;

    net_ensure_hw();

    if (dns_cache_lookup(hostname, out_ipv4) == 0) {
        return 0;
    }

    netif = netif_get_default();
    if (!netif) return -1;

    qn = 0;
    while (qn < 255 && hostname[qn]) {
        qname[qn] = hostname[qn];
        qn++;
    }
    qname[qn] = 0;
    if (hostname[qn]) return -1;

    query = (uint8_t *)kmalloc(512);
    if (!query) return -1;
    pending_cname = (char *)kmalloc(256);
    if (!pending_cname) { kfree(query); return -1; }
    sc = dns_server_count();
    sc6 = dns6_server_count();
    if (sc + sc6 <= 0) { kfree(query); kfree(pending_cname); pending_cname = NULL; return -1; }

    for (depth = 0; depth < 4; depth++) {
        hdr = (dns_header_t *)query;
        id = dns_id_counter++;
        hdr->id = htons(id);
        hdr->flags = htons(DNS_FLAG_RD);
        hdr->qdcount = htons(1);
        hdr->ancount = 0;
        hdr->nscount = 0;
        hdr->arcount = 0;

        name_len = dns_encode_name(qname, query + sizeof(dns_header_t), 512 - (int)sizeof(dns_header_t) - 4);
        if (name_len < 0) { kfree(query); kfree(pending_cname); pending_cname = NULL; return -1; }

        qtype = query + sizeof(dns_header_t) + name_len;
        qtype[0] = 0;
        qtype[1] = DNS_TYPE_A;
        qtype[2] = 0;
        qtype[3] = DNS_CLASS_IN;

        query_len = sizeof(dns_header_t) + name_len + 4;

        pending_id = id;
        pending_qtype = DNS_TYPE_A;
        pending_resolved = 0;
        pending_cname_set = 0;
        pending_ttl = 300;

        for (si = 0; si < sc + sc6; si++) {
            if (si < sc) {
                srv = dns_server_at(si);
                send_result = udp_send(netif, srv, 53, DNS_PORT, query, query_len);
            } else {
                srv6 = dns6_server_at(si - sc);
                send_result = udp_send6(netif, srv6, 53, DNS_PORT, query, query_len);
            }
            if (send_result < 0) continue;

            timeout_ticks = pit_ms_to_ticks(timeout_ms / (uint64_t)(sc + sc6));
            start = pit_get_ticks();
            while (!pending_resolved) {
                gen = descriptor_ready_generation();
                __asm__ volatile("sti");
                netif_poll_all();
                if (task_has_pending_signals()) {
                    kfree(query);
                    kfree(pending_cname);
                    pending_cname = NULL;
                    return -1;
                }
                if (pit_get_ticks() - start > timeout_ticks) {
                    break;
                }
                descriptor_ready_wait(gen, pit_ms_to_ticks(10));
            }
            if (pending_resolved) break;
        }
        if (!pending_resolved) { kfree(query); kfree(pending_cname); pending_cname = NULL; return -1; }
        if (!pending_cname_set) break;
        qn = 0;
        while (pending_cname[qn] && qn < 255) {
            qname[qn] = pending_cname[qn];
            qn++;
        }
        qname[qn] = 0;
    }
    kfree(query);
    kfree(pending_cname);
    pending_cname = NULL;

    if (!pending_resolved || pending_cname_set) return -1;
    *out_ipv4 = pending_result;
    dns_cache_add(hostname, pending_result, pending_ttl);
    dns_cache_add(qname, pending_result, pending_ttl);
    return 0;
}

int dns_resolve_timeout(const char *hostname, ipv4_addr_t *out_ipv4, uint64_t timeout_ms) {
    int result;

    mutex_lock(&dns_resolve_lock);
    result = dns_resolve_timeout_locked(hostname, out_ipv4, timeout_ms);
    mutex_unlock(&dns_resolve_lock);
    return result;
}

static int dns_resolve6_locked(const char *hostname, ipv6_addr_t *out_ipv6) {
    netif_t *netif;
    uint8_t *query;
    dns_header_t *hdr;
    uint16_t id;
    int name_len;
    int send_result;
    uint8_t *qtype;
    uint64_t query_len;
    uint64_t timeout_ticks;
    uint64_t start;
    uint64_t gen;
    int si;
    int sc;
    int sc6;
    ipv4_addr_t srv;
    ipv6_addr_t srv6;

    if (!hostname || !out_ipv6) return -1;

    net_ensure_hw();

    netif = netif_get_default();
    if (!netif) return -1;

    sc = dns_server_count();
    sc6 = dns6_server_count();
    if (sc + sc6 <= 0) return -1;

    query = (uint8_t *)kmalloc(512);
    if (!query) return -1;

    hdr = (dns_header_t *)query;
    id = dns_id_counter++;
    hdr->id = htons(id);
    hdr->flags = htons(DNS_FLAG_RD);
    hdr->qdcount = htons(1);
    hdr->ancount = 0;
    hdr->nscount = 0;
    hdr->arcount = 0;

    name_len = dns_encode_name(hostname, query + sizeof(dns_header_t), 512 - (int)sizeof(dns_header_t) - 4);
    if (name_len < 0) { kfree(query); return -1; }

    qtype = query + sizeof(dns_header_t) + name_len;
    qtype[0] = 0;
    qtype[1] = DNS_TYPE_AAAA;
    qtype[2] = 0;
    qtype[3] = DNS_CLASS_IN;

    query_len = sizeof(dns_header_t) + name_len + 4;

    pending_id = id;
    pending_qtype = DNS_TYPE_AAAA;
    pending_resolved = 0;

    for (si = 0; si < sc + sc6; si++) {
        if (si < sc) {
            srv = dns_server_at(si);
            send_result = udp_send(netif, srv, 53, DNS_PORT, query, query_len);
        } else {
            srv6 = dns6_server_at(si - sc);
            send_result = udp_send6(netif, srv6, 53, DNS_PORT, query, query_len);
        }
        if (send_result < 0) continue;

        timeout_ticks = pit_ms_to_ticks(5000 / (uint64_t)(sc + sc6));
        start = pit_get_ticks();
        while (!pending_resolved) {
            gen = descriptor_ready_generation();
            __asm__ volatile("sti");
            netif_poll_all();
            if (task_has_pending_signals()) {
                kfree(query);
                return -1;
            }
            if (pit_get_ticks() - start > timeout_ticks) {
                break;
            }
            descriptor_ready_wait(gen, pit_ms_to_ticks(10));
        }
        if (pending_resolved) break;
    }
    kfree(query);
    if (!pending_resolved) return -1;

    memcpy(out_ipv6, &pending_result6, sizeof(ipv6_addr_t));
    return 0;
}

int dns_resolve6(const char *hostname, ipv6_addr_t *out_ipv6) {
    int result;

    mutex_lock(&dns_resolve_lock);
    result = dns_resolve6_locked(hostname, out_ipv6);
    mutex_unlock(&dns_resolve_lock);
    return result;
}

static void dns_handle_packet(uint8_t *data, uint64_t len) {
    dns_header_t *hdr;
    uint16_t id;
    uint16_t flags;
    uint16_t qdcount;
    uint16_t ancount;
    uint64_t offset;
    uint16_t qi;
    uint16_t ai;
    char name[256];
    int new_offset;
    uint16_t rtype;
    uint16_t rclass;
    uint16_t rdlength;

    if (!data || len < sizeof(dns_header_t)) return;

    hdr = (dns_header_t *)data;
    id = ntohs(hdr->id);
    flags = ntohs(hdr->flags);

    if (!(flags & DNS_FLAG_QR)) return;
    if (id != pending_id) return;
    if ((flags & DNS_FLAG_RCODE) != 0) return;

    qdcount = ntohs(hdr->qdcount);
    ancount = ntohs(hdr->ancount);

    if (ancount == 0) return;

    offset = sizeof(dns_header_t);

    for (qi = 0; qi < qdcount; qi++) {
        new_offset = dns_decode_name(data, len, offset, name, sizeof(name));
        if (new_offset < 0 || (uint64_t)new_offset + 4 > len) return;
        offset = (uint64_t)new_offset + 4;
    }

    for (ai = 0; ai < ancount && offset < len; ai++) {
        new_offset = dns_decode_name(data, len, offset, name, sizeof(name));
        if (new_offset < 0) return;
        offset = new_offset;

        if (offset + 10 > len) break;
        rtype = (data[offset] << 8) | data[offset + 1];
        rclass = (data[offset + 2] << 8) | data[offset + 3];
        pending_ttl = ((uint32_t)data[offset + 4] << 24) |
                      ((uint32_t)data[offset + 5] << 16) |
                      ((uint32_t)data[offset + 6] << 8) |
                      (uint32_t)data[offset + 7];
        rdlength = (data[offset + 8] << 8) | data[offset + 9];
        offset += 10;
        if (rdlength > len - offset) return;
        if (rclass != DNS_CLASS_IN) {
            offset += rdlength;
            continue;
        }

        if (pending_qtype == DNS_TYPE_A && rtype == DNS_TYPE_A && rdlength == 4 && offset + 4 <= len) {
            pending_result.octets[0] = data[offset];
            pending_result.octets[1] = data[offset + 1];
            pending_result.octets[2] = data[offset + 2];
            pending_result.octets[3] = data[offset + 3];
            pending_resolved = 1;
            return;
        }

        if (pending_qtype == DNS_TYPE_A && rtype == DNS_TYPE_CNAME &&
            offset + rdlength <= len) {
            if (pending_cname) {
                pending_cname[0] = 0;
                new_offset = dns_decode_name(data, len, offset, pending_cname, 256);
                if (new_offset < 0 || (uint64_t)new_offset != offset + rdlength)
                    return;
                if (pending_cname[0]) {
                    pending_cname_set = 1;
                    pending_resolved = 1;
                    return;
                }
            }
        }

        if (pending_qtype == DNS_TYPE_AAAA && rtype == DNS_TYPE_AAAA && rdlength == 16 && offset + 16 <= len) {
            memcpy(&pending_result6.octets[0], data + offset, 16);
            pending_resolved = 1;
            return;
        }

        offset += rdlength;
    }
}

void dns_receive(netif_t *netif, ipv4_addr_t src, uint16_t src_port, uint8_t *data, uint64_t len) {
    (void)netif;
    if (src_port != DNS_PORT) return;
    if (!dns_is_server(src)) return;
    dns_handle_packet(data, len);
}

void dns_receive6(netif_t *netif, const ipv6_addr_t *src, uint16_t src_port, uint8_t *data, uint64_t len) {
    (void)netif;
    if (src_port != DNS_PORT) return;
    if (!dns6_is_server(src)) return;
    dns_handle_packet(data, len);
}

void dns_cache_print(void) {
    int i;

    if (!dns_cache)
        return;

    for (i = 0; i < dns_cache_capacity; i++) {
        if (dns_cache[i].has_ipv4) {
            printf("%s -> %u.%u.%u.%u\n",
                   dns_cache[i].name,
                   dns_cache[i].ipv4.octets[0], dns_cache[i].ipv4.octets[1],
                   dns_cache[i].ipv4.octets[2], dns_cache[i].ipv4.octets[3]);
        }
    }
}
