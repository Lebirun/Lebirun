#include <lebirun/drivers/net/tcp.h>
#include <lebirun/drivers/net/ipv4.h>
#include <lebirun/drivers/net/net.h>
#include <lebirun/mem_map.h>
#include <lebirun/tty.h>
#include <lebirun/pit.h>
#include <lebirun/task.h>
#include <lebirun/spinlock.h>
#include <lebirun/rng.h>
#include <lebirun/timekeeping.h>
#include <string.h>
#include <errno.h>

typedef struct tcp_timewait {
    ipv4_addr_t local_ip;
    ipv4_addr_t remote_ip;
    uint16_t local_port;
    uint16_t remote_port;
    uint32_t send_next;
    uint32_t recv_next;
    uint64_t expire;
    netif_t *netif;
    uint8_t ttl;
    struct tcp_timewait *next;
} tcp_timewait_t;

static tcp_socket_t *tcp_sockets = NULL;
static tcp_listener_t *tcp_listeners = NULL;
static tcp_timewait_t *tcp_timewaits = NULL;
static spinlock_t tcp_lock = {0};
static uint64_t tcp_lock_irqsave(void) {
    uint64_t f;
    __asm__ volatile ("pushf; pop %0; cli" : "=r"(f) :: "memory");
    spin_lock(&tcp_lock);
    return f;
}
static void tcp_lock_irqrestore(uint64_t f) {
    spin_unlock(&tcp_lock);
    if (f & (1 << 9)) __asm__ volatile ("sti" ::: "memory");
}
static uint16_t tcp_ephemeral_port = 49152;
static uint64_t tcp_isn_key[2];

static uint32_t tcp_new_isn(ipv4_addr_t lip, uint16_t lport,
                            ipv4_addr_t rip, uint16_t rport) {
    uint64_t h;
    uint32_t a;
    uint32_t b;

    while (!tcp_isn_key[0] && !tcp_isn_key[1]) rng_fill(tcp_isn_key, sizeof(tcp_isn_key));
    memcpy(&a, lip.octets, 4);
    memcpy(&b, rip.octets, 4);
    h = tcp_isn_key[0] ^ ((uint64_t)a << 32 | b);
    h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ULL;
    h ^= tcp_isn_key[1] ^ ((uint64_t)lport << 16 | rport);
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBULL;
    h ^= h >> 31;
    return (uint32_t)h + (uint32_t)(timekeeping_monotonic_ns() >> 12);
}

#define TCP_RETX_TIMEOUT_MS 1000
#define TCP_RTO_MIN_MS 200
#define TCP_RTO_MAX_MS 60000
#define TCP_RETX_MAX_RETRIES 15
#define TCP_RCV_WSCALE 2
#define TCP_RCV_MAX ((uint32_t)TCP_WINDOW_SIZE << TCP_RCV_WSCALE)
#define SEQ_LT(a, b) ((int32_t)((a) - (b)) < 0)
#define SEQ_GT(a, b) ((int32_t)((a) - (b)) > 0)
#define TCP_2MSL_MS 60000
#define TCP_KEEPIDLE_MS 60000
#define TCP_KEEPINTVL_MS 10000
#define TCP_KEEPMAX_PROBES 6

static int tcp_send_segment(tcp_socket_t *sock, uint8_t flags, uint8_t *data, uint64_t len);

static void tcp_retx_queue_add(tcp_socket_t *sock, uint8_t *data, uint64_t len, uint32_t seq) {
    tcp_retx_seg_t *seg;

    if (!sock || !data || len == 0) return;
    if (!SEQ_GT(seq + (uint32_t)len, sock->send_una)) return;
    if (len > SIZE_MAX - sizeof(*seg)) return;
    seg = kmalloc(sizeof(*seg) + len);
    if (!seg) return;
    memcpy(seg->data, data, len);
    seg->len = len;
    seg->seq = seq;
    seg->send_time = pit_get_ticks();
    seg->retries = 0;
    seg->sacked = 0;
    seg->next = NULL;

    if (sock->retx_tail) {
        sock->retx_tail->next = seg;
    } else {
        sock->retx_head = seg;
    }
    sock->retx_tail = seg;
    sock->retx_count++;
}

static void tcp_rtt_sample(tcp_socket_t *sock, uint64_t rtt) {
    int64_t delta;
    uint64_t rto;

    if (rtt == 0) rtt = 1;
    if (!sock->srtt) {
        sock->srtt = (uint32_t)(rtt << 3);
        sock->rttvar = (uint32_t)(rtt << 1);
    } else {
        delta = (int64_t)rtt - (sock->srtt >> 3);
        sock->srtt = (uint32_t)((int64_t)sock->srtt + delta);
        if (delta < 0) delta = -delta;
        delta -= sock->rttvar >> 2;
        sock->rttvar = (uint32_t)((int64_t)sock->rttvar + delta);
    }
    rto = (sock->srtt >> 3) + (sock->rttvar ? sock->rttvar : 1);
    if (rto < pit_ms_to_ticks(TCP_RTO_MIN_MS)) rto = pit_ms_to_ticks(TCP_RTO_MIN_MS);
    if (rto > pit_ms_to_ticks(TCP_RTO_MAX_MS)) rto = pit_ms_to_ticks(TCP_RTO_MAX_MS);
    sock->retransmit_timeout = rto;
}

static void tcp_retx_queue_ack(tcp_socket_t *sock, uint32_t ack_num) {
    tcp_retx_seg_t *seg;
    uint64_t now;
    uint64_t rtt;

    now = pit_get_ticks();
    rtt = 0;
    while (sock->retx_head) {
        seg = sock->retx_head;
        if ((int32_t)(ack_num - (seg->seq + seg->len)) < 0)
            break;
        rtt = seg->retries ? 0 : now - seg->send_time + 1;
        sock->retx_head = seg->next;
        if (!sock->retx_head)
            sock->retx_tail = NULL;
        sock->retx_count--;
        kfree(seg);
    }
    if (rtt) tcp_rtt_sample(sock, rtt - 1);
    if (sock->retx_head) sock->retx_head->send_time = now;
}

static void tcp_retransmit(tcp_socket_t *sock, tcp_retx_seg_t *seg) {
    uint32_t saved;

    saved = sock->send_next;
    sock->send_next = seg->seq;
    tcp_send_segment(sock, TCP_FLAG_ACK | TCP_FLAG_PSH, seg->data, seg->len);
    sock->send_next = saved;
    seg->retries++;
    seg->send_time = pit_get_ticks();
}

static tcp_retx_seg_t *tcp_first_hole(tcp_socket_t *sock) {
    tcp_retx_seg_t *seg;

    for (seg = sock->retx_head; seg && seg->sacked; seg = seg->next) ;
    return seg ? seg : sock->retx_head;
}

static uint32_t tcp_half_flight(tcp_socket_t *sock) {
    uint32_t flight;

    flight = sock->send_next - sock->send_una;
    return flight / 2 > 2u * sock->mss ? flight / 2 : 2u * sock->mss;
}

static void tcp_ack(tcp_socket_t *sock, uint32_t ack, uint32_t window,
                    uint64_t payload_len, int sacked) {
    uint32_t acked;
    uint32_t flight;

    if (SEQ_GT(ack, sock->send_next)) return;
    if (SEQ_GT(ack, sock->send_una)) {
        acked = ack - sock->send_una;
        sock->send_una = ack;
        sock->dupacks = 0;
        tcp_retx_queue_ack(sock, ack);
        if (sock->in_recovery) {
            if (!SEQ_LT(ack, sock->recover)) {
                flight = sock->send_next - ack + sock->mss;
                sock->cwnd = flight < sock->ssthresh ? flight : sock->ssthresh;
                sock->in_recovery = 0;
            } else {
                sock->cwnd = (sock->cwnd > acked ? sock->cwnd - acked : 0) +
                             sock->mss;
                if (sock->retx_head)
                    tcp_retransmit(sock, tcp_first_hole(sock));
            }
        } else if (sock->cwnd < sock->ssthresh) {
            sock->cwnd += acked < sock->mss ? acked : sock->mss;
        } else {
            sock->cwnd += (uint32_t)((uint64_t)sock->mss * sock->mss / sock->cwnd) + 1;
        }
        if (sock->cwnd > TCP_RCV_MAX << 4) sock->cwnd = TCP_RCV_MAX << 4;
    } else if (ack == sock->send_una && payload_len == 0 && sock->retx_head &&
               (window == sock->send_window || sacked)) {
        sock->dupacks++;
        if (sock->in_recovery) {
            sock->cwnd += sock->mss;
        } else if (sock->dupacks == 3 && SEQ_GT(ack, sock->recover)) {
            sock->ssthresh = tcp_half_flight(sock);
            sock->recover = sock->send_next;
            sock->in_recovery = 1;
            sock->cwnd = sock->ssthresh + 3u * sock->mss;
            tcp_retransmit(sock, tcp_first_hole(sock));
        }
    }
    sock->send_window = window;
}

static void tcp_retx_queue_free(tcp_socket_t *sock) {
    tcp_retx_seg_t *seg;
    tcp_retx_seg_t *next;

    seg = sock->retx_head;
    while (seg) {
        next = seg->next;
        kfree(seg);
        seg = next;
    }
    sock->retx_head = NULL;
    sock->retx_tail = NULL;
    sock->retx_count = 0;
    while ((seg = sock->ooo_head)) {
        sock->ooo_head = seg->next;
        kfree(seg);
    }
}

static uint32_t tcp_rcv_wnd(tcp_socket_t *sock) {
    uint64_t used;
    uint32_t max;

    max = sock->ws_ok ? TCP_RCV_MAX : TCP_WINDOW_SIZE;
    used = sock->recv_buffer_size ? (sock->recv_buffer_tail + sock->recv_buffer_size -
                                     sock->recv_buffer_head) % sock->recv_buffer_size : 0;
    return used >= max ? 0 : (uint32_t)(max - used);
}

static uint32_t tcp_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void tcp_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static int tcp_parse_opts(tcp_socket_t *sock, uint8_t *opt, uint64_t len,
                          uint16_t *mss, int *wscale) {
    tcp_retx_seg_t *seg;
    uint32_t left;
    uint32_t right;
    uint64_t i;
    uint64_t b;
    int found;

    i = 0;
    found = 0;
    while (i < len && opt[i]) {
        if (opt[i] == 1) { i++; continue; }
        if (i + 1 >= len || opt[i + 1] < 2 || i + opt[i + 1] > len) break;
        if (mss && opt[i] == 2 && opt[i + 1] == 4) *mss = (uint16_t)((opt[i + 2] << 8) | opt[i + 3]);
        if (wscale && opt[i] == 3 && opt[i + 1] == 3) *wscale = opt[i + 2] > 14 ? 14 : opt[i + 2];
        if (opt[i] == 4 && opt[i + 1] == 2) found = 1;
        if (!mss && opt[i] == 5) {
            for (b = i + 2; b + 8 <= i + opt[i + 1]; b += 8) {
                left = tcp_be32(opt + b);
                right = tcp_be32(opt + b + 4);
                found = 1;
                for (seg = sock->retx_head; seg; seg = seg->next)
                    if (!SEQ_LT(seg->seq, left) &&
                        !SEQ_GT(seg->seq + (uint32_t)seg->len, right))
                        seg->sacked = 1;
            }
        }
        i += opt[i + 1];
    }
    return found;
}

static void tcp_syn_opts(tcp_socket_t *sock, uint8_t *data, uint64_t header_len) {
    uint16_t mss;
    int wscale;

    mss = 536;
    wscale = -1;
    sock->sack_ok = (uint8_t)tcp_parse_opts(sock, data + 20, header_len - 20,
                                            &mss, &wscale);
    if (mss >= 64 && mss < sock->mss) sock->mss = mss;
    sock->ws_ok = wscale >= 0;
    sock->ws_shift = wscale >= 0 ? (uint8_t)wscale : 0;
}

static uint64_t tcp_sack_opts(tcp_socket_t *sock, uint8_t *opt) {
    tcp_retx_seg_t *seg;
    uint32_t left;
    uint32_t right;
    int n;

    if (!sock->sack_ok || !sock->ooo_head) return 0;
    opt[0] = 1;
    opt[1] = 1;
    opt[2] = 5;
    n = 0;
    seg = sock->ooo_head;
    while (seg && n < 4) {
        left = seg->seq;
        right = seg->seq + (uint32_t)seg->len;
        while ((seg = seg->next) && !SEQ_GT(seg->seq, right))
            if (SEQ_GT(seg->seq + (uint32_t)seg->len, right))
                right = seg->seq + (uint32_t)seg->len;
        tcp_put_be32(opt + 4 + n * 8, left);
        tcp_put_be32(opt + 8 + n * 8, right);
        n++;
    }
    opt[3] = (uint8_t)(2 + n * 8);
    return 4 + (uint64_t)n * 8;
}

void KERNEL_INIT tcp_init(void) {
    tcp_sockets = NULL;
    tcp_ephemeral_port = 49152;
}

static uint16_t tcp_alloc_port(void) {
    uint16_t start;
    uint16_t port;
    uint64_t f;
    tcp_socket_t *s;
    tcp_listener_t *l;
    tcp_timewait_t *tw;

    f = tcp_lock_irqsave();
    start = tcp_ephemeral_port;
    port = start;
    do {
        port = tcp_ephemeral_port++;
        if (tcp_ephemeral_port >= 65500) {
            tcp_ephemeral_port = 49152;
        }
        for (l = tcp_listeners; l; l = l->next) {
            if (l->port == port) break;
        }
        if (l) continue;
        for (s = tcp_sockets; s; s = s->next) {
            if (s->local_port == port) break;
        }
        if (s) continue;
        for (tw = tcp_timewaits; tw; tw = tw->next) {
            if (tw->local_port == port) break;
        }
        if (!tw) break;
    } while (tcp_ephemeral_port != start);
    tcp_lock_irqrestore(f);
    return port;
}

static int tcp_send_segment_mode(tcp_socket_t *sock, uint8_t flags, uint8_t *data,
                                 uint64_t len, int nonblocking) {
    uint64_t header_len;
    uint64_t tcp_len;
    uint8_t *frame;
    uint8_t *packet;
    tcp_header_t *tcp;
    int result;
    uint16_t mss;
    uint8_t opts[40];
    uint64_t opt_len;
    uint64_t flags_saved;

    if (!sock || !sock->netif) return -1;

    opt_len = 0;
    if (flags & TCP_FLAG_SYN) {
        mss = TCP_MSS;
        if (sock->netif->mtu > 40 && sock->netif->mtu - 40 < mss) mss = (uint16_t)(sock->netif->mtu - 40);
        opts[0] = 2;
        opts[1] = 4;
        opts[2] = (uint8_t)(mss >> 8);
        opts[3] = (uint8_t)mss;
        opt_len = 4;
        if (!(flags & TCP_FLAG_ACK) || sock->ws_ok) {
            opts[4] = 1;
            opts[5] = 3;
            opts[6] = 3;
            opts[7] = TCP_RCV_WSCALE;
            opt_len = 8;
        }
        if (!(flags & TCP_FLAG_ACK) || sock->sack_ok) {
            opts[opt_len] = 1;
            opts[opt_len + 1] = 1;
            opts[opt_len + 2] = 4;
            opts[opt_len + 3] = 2;
            opt_len += 4;
        }
    } else if (flags & TCP_FLAG_ACK) {
        opt_len = tcp_sack_opts(sock, opts);
    }
    header_len = 20 + opt_len;
    if (len > ETH_MTU - sizeof(ipv4_header_t) - header_len) return -1;
    tcp_len = header_len + len;
    frame = kmalloc(IPV4_TX_HEADROOM + tcp_len);
    if (!frame) return -1;
    packet = frame + IPV4_TX_HEADROOM;

    flags_saved = tcp_lock_irqsave();
    sock->recv_window = tcp_rcv_wnd(sock);
    tcp_lock_irqrestore(flags_saved);

    tcp = (tcp_header_t *)packet;
    tcp->src_port = htons(sock->local_port);
    tcp->dest_port = htons(sock->remote_port);
    tcp->seq_num = htonl(sock->send_next);
    tcp->ack_num = htonl(sock->recv_next);
    tcp->data_offset = (header_len / 4) << 4;
    tcp->flags = flags;
    tcp->window = htons((uint16_t)(!(flags & TCP_FLAG_SYN) && sock->ws_ok ?
                                   sock->recv_window >> TCP_RCV_WSCALE :
                                   sock->recv_window > TCP_WINDOW_SIZE ?
                                   TCP_WINDOW_SIZE : sock->recv_window));
    tcp->checksum = 0;
    tcp->urgent = 0;

    memcpy(packet + 20, opts, opt_len);

    if (data && len > 0) {
        memcpy(packet + header_len, data, len);
    }

    tcp->checksum = ipv4_transport_checksum(sock->local_ip, sock->remote_ip,
                                            IP_PROTO_TCP, packet, tcp_len);

    if (flags & (TCP_FLAG_SYN | TCP_FLAG_FIN)) sock->send_next++;
    if (len > 0) sock->send_next += (uint32_t)len;
    result = nonblocking ?
        ipv4_try_send_frame(sock->netif, sock->remote_ip, IP_PROTO_TCP,
                            frame, tcp_len, sock->ttl) :
        ipv4_send_frame(sock->netif, sock->remote_ip, IP_PROTO_TCP,
                        frame, tcp_len, sock->ttl);
    kfree(frame);

    if (result != 0) {
        sock->send_next -= (uint32_t)len;
        if (flags & (TCP_FLAG_SYN | TCP_FLAG_FIN)) sock->send_next--;
    }

    return result;
}

static int tcp_send_segment(tcp_socket_t *sock, uint8_t flags, uint8_t *data, uint64_t len) {
    return tcp_send_segment_mode(sock, flags, data, len, 0);
}

static void tcp_timewait_ack(tcp_timewait_t *tw) {
    tcp_socket_t tmp;

    memset(&tmp, 0, sizeof(tmp));
    tmp.local_ip = tw->local_ip;
    tmp.remote_ip = tw->remote_ip;
    tmp.local_port = tw->local_port;
    tmp.remote_port = tw->remote_port;
    tmp.send_next = tw->send_next;
    tmp.recv_next = tw->recv_next;
    tmp.netif = tw->netif;
    tmp.ttl = tw->ttl;
    tcp_send_segment(&tmp, TCP_FLAG_ACK, NULL, 0);
}

static void tcp_timewait_add(tcp_socket_t *sock) {
    tcp_timewait_t *tw;
    uint64_t f;

    tw = (tcp_timewait_t *)kmalloc(sizeof(*tw));
    if (!tw) return;
    tw->local_ip = sock->local_ip;
    tw->remote_ip = sock->remote_ip;
    tw->local_port = sock->local_port;
    tw->remote_port = sock->remote_port;
    tw->send_next = sock->send_next;
    tw->recv_next = sock->recv_next;
    tw->expire = sock->tw_enter + pit_ms_to_ticks(TCP_2MSL_MS);
    tw->netif = sock->netif;
    tw->ttl = sock->ttl;
    f = tcp_lock_irqsave();
    tw->next = tcp_timewaits;
    tcp_timewaits = tw;
    tcp_lock_irqrestore(f);
}

static void tcp_timewait_drop(tcp_timewait_t *tw) {
    tcp_timewait_t **link;
    uint64_t f;

    f = tcp_lock_irqsave();
    for (link = &tcp_timewaits; *link; link = &(*link)->next) {
        if (*link == tw) {
            *link = tw->next;
            break;
        }
    }
    tcp_lock_irqrestore(f);
    kfree(tw);
}

static tcp_timewait_t *tcp_timewait_find(uint16_t local_port,
                                         ipv4_addr_t remote_ip,
                                         uint16_t remote_port) {
    tcp_timewait_t *tw;

    for (tw = tcp_timewaits; tw; tw = tw->next)
        if (tw->local_port == local_port && tw->remote_port == remote_port &&
            ipv4_eq(tw->remote_ip, remote_ip))
            return tw;
    return NULL;
}

tcp_socket_t *tcp_socket_create(void) {
    tcp_socket_t *sock;

    sock = (tcp_socket_t *)kmalloc(sizeof(tcp_socket_t));
    if (!sock) return NULL;

    memset(sock, 0, sizeof(tcp_socket_t));

    sock->state = TCP_STATE_CLOSED;
    sock->local_port = tcp_alloc_port();
    sock->ttl = 64;
    sock->recv_window = TCP_WINDOW_SIZE;
    sock->send_window = TCP_WINDOW_SIZE;
    sock->mss = TCP_MSS;
    sock->cwnd = 10 * TCP_MSS;
    sock->ssthresh = 65535;
    sock->user_timeout = 0;

    sock->recv_buffer_size = 0;
    sock->recv_buffer = NULL;

    sock->netif = netif_get_default();
    sock->retx_head = NULL;
    sock->retx_tail = NULL;
    sock->retx_count = 0;
    sock->retransmit_timeout = pit_ms_to_ticks(TCP_RETX_TIMEOUT_MS);
    sock->last_ack_time = pit_get_ticks();
    {
        uint64_t f = tcp_lock_irqsave();
        sock->next = tcp_sockets;
        tcp_sockets = sock;
        tcp_lock_irqrestore(f);
    }

    return sock;
}

void tcp_socket_close(tcp_socket_t *sock) {
    tcp_socket_t **prev;

    if (!sock) return;

    {
        uint64_t f = tcp_lock_irqsave();
        prev = &tcp_sockets;
        while (*prev) {
            if (*prev == sock) {
                *prev = sock->next;
                break;
            }
            prev = &(*prev)->next;
        }
        tcp_lock_irqrestore(f);
    }

    if (sock->state == TCP_STATE_TIME_WAIT &&
        pit_get_ticks() - sock->tw_enter < pit_ms_to_ticks(TCP_2MSL_MS))
        tcp_timewait_add(sock);
    tcp_retx_queue_free(sock);
    if (sock->recv_buffer) kfree(sock->recv_buffer);
    kfree(sock);
}

int tcp_connect_start(tcp_socket_t *sock, ipv4_addr_t dest, uint16_t port) {
    net_ensure_hw();
    if (!sock || sock->state != TCP_STATE_CLOSED) return -1;
    if (!sock->netif) sock->netif = netif_get_default();
    if (!sock->netif) return -1;

    sock->remote_ip = dest;
    sock->remote_port = port;
    sock->local_ip = sock->netif->ipv4;
    sock->send_next = tcp_new_isn(sock->local_ip, sock->local_port,
                                  dest, port);
    sock->send_una = sock->send_next;
    sock->recover = sock->send_next;
    sock->recv_next = 0;
    sock->ws_ok = 0;
    sock->sack_ok = 0;

    sock->state = TCP_STATE_SYN_SENT;

    if (tcp_send_segment(sock, TCP_FLAG_SYN, NULL, 0) < 0) {
        sock->state = TCP_STATE_CLOSED;
        return -1;
    }
    sock->ka_last = pit_get_ticks();
    sock->ka_probes = 0;
    return 0;
}

int tcp_connect(tcp_socket_t *sock, ipv4_addr_t dest, uint16_t port, uint64_t timeout_ms) {
    uint64_t timeout_ticks;
    uint64_t start;
    uint64_t last_syn;
    uint64_t syn_interval;
    uint32_t syn_saved;

    if (tcp_connect_start(sock, dest, port) < 0) return -1;

    timeout_ticks = pit_ms_to_ticks(timeout_ms);
    start = pit_get_ticks();
    last_syn = start;
    syn_interval = pit_ms_to_ticks(500);
    syn_saved = sock->send_next - 1;
    while (sock->state == TCP_STATE_SYN_SENT) {
        __asm__ volatile("sti");
        netif_poll_all();
        tcp_tick();
        if (task_has_pending_signals()) {
            sock->state = TCP_STATE_CLOSED;
            return -1;
        }
        if (pit_get_ticks() - start > timeout_ticks) {
            sock->state = TCP_STATE_CLOSED;
            return -1;
        }
        if (pit_get_ticks() - last_syn > syn_interval) {
            sock->send_next = syn_saved;
            tcp_send_segment(sock, TCP_FLAG_SYN, NULL, 0);
            last_syn = pit_get_ticks();
        }
        schedule();
    }

    return sock->state == TCP_STATE_ESTABLISHED ? 0 : -1;
}

static uint32_t tcp_send_space(const tcp_socket_t *sock) {
    uint32_t flight;
    uint32_t window;

    if (sock->state != TCP_STATE_ESTABLISHED &&
        sock->state != TCP_STATE_CLOSE_WAIT) return 0;
    flight = sock->send_next - sock->send_una;
    window = sock->cwnd < sock->send_window ? sock->cwnd : sock->send_window;
    return window > flight ? window - flight : 0;
}

int tcp_can_send(const tcp_socket_t *sock) {
    return tcp_send_space(sock) != 0;
}

int tcp_send_mode(tcp_socket_t *sock, uint8_t *data, uint64_t len,
                  int nonblocking, uint64_t timeout_ticks) {
    uint64_t sent;
    uint64_t start;
    uint64_t chunk;
    uint32_t seq_before;
    uint32_t available;
    uint32_t payload;
    int result;

    if (!sock) return -EIO;
    sent = 0;
    start = pit_get_ticks();
    while (sent < len) {
        if (sock->state != TCP_STATE_ESTABLISHED &&
            sock->state != TCP_STATE_CLOSE_WAIT)
            return sent ? (int)sent : -EPIPE;
        available = tcp_send_space(sock);
        if (!available) goto wait_for_space;

        payload = sock->mss;
        if (sock->sack_ok && sock->ooo_head && payload > 36) payload -= 36;
        chunk = len - sent;
        if (chunk > payload) chunk = payload;
        if (chunk > available) chunk = available;

        seq_before = sock->send_next;
        result = tcp_send_segment_mode(sock, TCP_FLAG_ACK |
                                       (sock->cork ? 0 : TCP_FLAG_PSH),
                                       data + sent, chunk,
                                       nonblocking || timeout_ticks != UINT64_MAX);
        if (result == -EAGAIN) goto wait_for_space;
        if (result != 0)
            return sent ? (int)sent : result == -EAGAIN ? -EAGAIN : -EIO;
        tcp_retx_queue_add(sock, data + sent, chunk, seq_before);
        sent += chunk;
        sock->ka_last = pit_get_ticks();
        sock->ka_probes = 0;

        if (!nonblocking) {
            __asm__ volatile("sti");
            netif_poll_all();
            tcp_tick();
            schedule();
        }
        continue;

wait_for_space:
        if (nonblocking || (timeout_ticks != UINT64_MAX &&
            pit_get_ticks() - start >= timeout_ticks))
            return sent ? (int)sent : -EAGAIN;
        if (task_has_pending_signals()) return sent ? (int)sent : -EINTR;
        __asm__ volatile("sti");
        netif_poll_all();
        tcp_tick();
        schedule();
    }
    return (int)sent;
}

int tcp_send(tcp_socket_t *sock, uint8_t *data, uint64_t len) {
    return tcp_send_mode(sock, data, len, 0, UINT64_MAX);
}

int tcp_receive_closed(const tcp_socket_t *sock) {
    return sock->state == TCP_STATE_CLOSE_WAIT ||
           sock->state == TCP_STATE_LAST_ACK ||
           sock->state == TCP_STATE_CLOSING ||
           sock->state == TCP_STATE_TIME_WAIT ||
           sock->state == TCP_STATE_CLOSED;
}

int tcp_recv(tcp_socket_t *sock, uint8_t *buffer, uint64_t len, uint64_t timeout_ms, int peek) {
    uint64_t timeout_ticks;
    uint64_t start;
    uint64_t available;
    uint64_t to_copy;
    uint64_t copied;
    uint32_t old_window;
    uint32_t new_window;
    uint64_t f;
    uint64_t generation;
    uint64_t frequency;

    if (!sock) return -EIO;
    if (!len) return 0;
    if (sock->state == TCP_STATE_SYN_SENT || sock->state == TCP_STATE_SYN_RCVD)
        return -EAGAIN;

    frequency = pit_get_frequency();
    timeout_ticks = UINT64_MAX;
    if (timeout_ms != UINT64_MAX && timeout_ms <= (UINT64_MAX - 999) / frequency)
        timeout_ticks = (timeout_ms * frequency + 999) / 1000;
    start = pit_get_ticks();

    while (sock->recv_buffer_head == sock->recv_buffer_tail) {
        if (sock->state == TCP_STATE_CLOSED && !__atomic_load_n(&sock->receive_eof, __ATOMIC_ACQUIRE))
            return -ECONNRESET;
        if (tcp_receive_closed(sock)) return 0;
        generation = descriptor_ready_generation();
        if (timeout_ms == 0) {
            netif_poll_all();
            if (sock->state == TCP_STATE_CLOSED && !__atomic_load_n(&sock->receive_eof, __ATOMIC_ACQUIRE) &&
                sock->recv_buffer_head == sock->recv_buffer_tail)
                return -ECONNRESET;
            break;
        }
        if (task_has_pending_signals()) return -EINTR;
        if (pit_get_ticks() - start >= timeout_ticks) return 0;
        __asm__ volatile("sti");
        netif_poll_all();
        tcp_tick();
        if (sock->recv_buffer_head == sock->recv_buffer_tail &&
            !tcp_receive_closed(sock))
            descriptor_ready_wait_owned_keys(generation, 1, NULL, 0);
    }

    available = 0;
    f = tcp_lock_irqsave();
    if (sock->recv_buffer_tail >= sock->recv_buffer_head) {
        available = sock->recv_buffer_tail - sock->recv_buffer_head;
    } else {
        available = sock->recv_buffer_size - sock->recv_buffer_head + sock->recv_buffer_tail;
    }

    if (available == 0) {
        tcp_lock_irqrestore(f);
        return 0;
    }

    old_window = tcp_rcv_wnd(sock);
    to_copy = available < len ? available : len;
    copied = sock->recv_buffer_size - sock->recv_buffer_head;
    if (copied > to_copy)
        copied = to_copy;
    memcpy(buffer, sock->recv_buffer + sock->recv_buffer_head, copied);
    if (copied < to_copy) {
        memcpy(buffer + copied, sock->recv_buffer, to_copy - copied);
        copied = to_copy;
    }
    if (peek) {
        tcp_lock_irqrestore(f);
        return copied;
    }
    sock->recv_buffer_head = (sock->recv_buffer_head + copied) % sock->recv_buffer_size;
    if (sock->recv_buffer_head == sock->recv_buffer_tail) {
        kfree(sock->recv_buffer);
        sock->recv_buffer = NULL;
        sock->recv_buffer_size = 0;
    }
    new_window = tcp_rcv_wnd(sock);
    tcp_lock_irqrestore(f);

    if (old_window < new_window / 2 && new_window >= old_window + sock->mss &&
        sock->state == TCP_STATE_ESTABLISHED) {
        tcp_send_segment(sock, TCP_FLAG_ACK, NULL, 0);
    }

    return copied;
}

int tcp_shutdown_write(tcp_socket_t *sock) {
    uint8_t previous;
    int result;

    previous = sock->state;
    if (previous != TCP_STATE_ESTABLISHED && previous != TCP_STATE_CLOSE_WAIT)
        return 0;
    sock->state = previous == TCP_STATE_ESTABLISHED ?
                  TCP_STATE_FIN_WAIT1 : TCP_STATE_LAST_ACK;
    sock->fin_send_time = pit_get_ticks();
    sock->fin_retries = 0;
    result = tcp_send_segment(sock, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
    if (result != 0) {
        sock->state = previous;
        return -EIO;
    }
    return 0;
}

int tcp_disconnect(tcp_socket_t *sock, uint64_t timeout_ms) {
    uint64_t timeout_ticks;
    uint64_t start;

    if (!sock) return -1;
    if (tcp_shutdown_write(sock) != 0) {
        sock->state = TCP_STATE_CLOSED;
        return -1;
    }
    timeout_ticks = pit_ms_to_ticks(timeout_ms);
    start = pit_get_ticks();
    while (sock->state == TCP_STATE_FIN_WAIT1 ||
           sock->state == TCP_STATE_FIN_WAIT2 ||
           sock->state == TCP_STATE_CLOSING ||
           sock->state == TCP_STATE_LAST_ACK) {
        if (task_has_pending_signals() || pit_get_ticks() - start >= timeout_ticks) {
            sock->state = TCP_STATE_CLOSED;
            return -1;
        }
        __asm__ volatile("sti");
        netif_poll_all();
        tcp_tick();
        schedule();
    }
    if (sock->state != TCP_STATE_TIME_WAIT) sock->state = TCP_STATE_CLOSED;
    return 0;
}

static void tcp_grow_recv_buffer(tcp_socket_t *sock, uint64_t required) {
    uint64_t old_size;
    uint64_t new_size;
    uint8_t *new_buf;
    uint64_t used;

    old_size = sock->recv_buffer_size;
    if (old_size == 0) {
        if (required < 2) required = 2;
        new_buf = (uint8_t *)kmalloc(required);
        if (!new_buf) return;
        sock->recv_buffer = new_buf;
        sock->recv_buffer_size = required;
        sock->recv_buffer_head = 0;
        sock->recv_buffer_tail = 0;
        return;
    }
    new_size = old_size;
    while (new_size < required) {
        if (new_size > UINT64_MAX / 2) {
            new_size = required;
            break;
        }
        new_size *= 2;
    }
    if (new_size <= old_size) return;
    new_buf = (uint8_t *)kmalloc(new_size);
    if (!new_buf) return;
    used = 0;
    if (sock->recv_buffer_tail >= sock->recv_buffer_head) {
        used = sock->recv_buffer_tail - sock->recv_buffer_head;
        memcpy(new_buf, sock->recv_buffer + sock->recv_buffer_head, used);
    } else {
        used = old_size - sock->recv_buffer_head + sock->recv_buffer_tail;
        memcpy(new_buf, sock->recv_buffer + sock->recv_buffer_head,
               old_size - sock->recv_buffer_head);
        memcpy(new_buf + old_size - sock->recv_buffer_head, sock->recv_buffer,
               sock->recv_buffer_tail);
    }
    kfree(sock->recv_buffer);
    sock->recv_buffer = new_buf;
    sock->recv_buffer_size = new_size;
    sock->recv_buffer_head = 0;
    sock->recv_buffer_tail = used;
}

static uint64_t tcp_rx_append(tcp_socket_t *sock, uint8_t *data, uint64_t len) {
    uint64_t f;
    uint64_t used;
    uint64_t n;
    uint64_t first;

    f = tcp_lock_irqsave();
    used = sock->recv_buffer_size ? (sock->recv_buffer_tail + sock->recv_buffer_size -
                                     sock->recv_buffer_head) % sock->recv_buffer_size : 0;
    if (sock->recv_buffer_size < used + len + 1)
        tcp_grow_recv_buffer(sock, used + len + 1);
    n = sock->recv_buffer_size > used + 1 ? sock->recv_buffer_size - 1 - used : 0;
    if (n > len) n = len;
    if (n) {
        first = sock->recv_buffer_size - sock->recv_buffer_tail;
        if (first > n) first = n;
        memcpy(sock->recv_buffer + sock->recv_buffer_tail, data, first);
        memcpy(sock->recv_buffer, data + first, n - first);
        sock->recv_buffer_tail = (sock->recv_buffer_tail + n) % sock->recv_buffer_size;
        sock->recv_next += (uint32_t)n;
    }
    tcp_lock_irqrestore(f);
    return n;
}

static void tcp_ooo_add(tcp_socket_t *sock, uint32_t seq, uint8_t *data, uint64_t len) {
    tcp_retx_seg_t **pp;
    tcp_retx_seg_t *seg;

    if (seq - sock->recv_next >= TCP_RCV_MAX) return;
    pp = &sock->ooo_head;
    while (*pp && (int32_t)((*pp)->seq - seq) < 0) pp = &(*pp)->next;
    if (*pp && (*pp)->seq == seq && (*pp)->len >= len) return;
    if (len > SIZE_MAX - sizeof(*seg)) return;
    seg = kmalloc(sizeof(*seg) + len);
    if (!seg) return;
    memcpy(seg->data, data, len);
    seg->seq = seq;
    seg->len = len;
    seg->next = *pp;
    *pp = seg;
}

static void tcp_ooo_drain(tcp_socket_t *sock) {
    tcp_retx_seg_t *seg;
    uint32_t off;

    while ((seg = sock->ooo_head) && (int32_t)(seg->seq - sock->recv_next) <= 0) {
        off = sock->recv_next - seg->seq;
        if (off < seg->len &&
            tcp_rx_append(sock, seg->data + off, seg->len - off) < seg->len - off)
            break;
        sock->ooo_head = seg->next;
        kfree(seg);
    }
}

static tcp_listener_t *tcp_find_listener(uint16_t port) {
    tcp_listener_t *l;

    l = tcp_listeners;
    while (l) {
        if (l->port == port) return l;
        l = l->next;
    }
    return NULL;
}

int tcp_listen(uint16_t port, int backlog) {
    tcp_listener_t *l;

    if (tcp_find_listener(port)) return -1;
    l = (tcp_listener_t *)kmalloc(sizeof(tcp_listener_t));
    if (!l) return -1;
    memset(l, 0, sizeof(tcp_listener_t));
    l->port = port;
    l->backlog = backlog < 1 ? 1 : backlog;
    {
        uint64_t f = tcp_lock_irqsave();
        l->next = tcp_listeners;
        tcp_listeners = l;
        tcp_lock_irqrestore(f);
    }
    return 0;
}

int tcp_update_listen(uint16_t port, int backlog) {
    tcp_listener_t *listener;
    uint64_t flags;

    flags = tcp_lock_irqsave();
    listener = tcp_find_listener(port);
    if (listener) __atomic_store_n(&listener->backlog, backlog, __ATOMIC_RELAXED);
    tcp_lock_irqrestore(flags);
    return listener ? 0 : -1;
}

void tcp_unlisten(uint16_t port) {
    tcp_listener_t *l;
    tcp_socket_t *sock;
    tcp_socket_t *next;
    tcp_socket_t *done;

    l = NULL;
    {
        uint64_t f = tcp_lock_irqsave();
        tcp_listener_t **prev = &tcp_listeners;
        while (*prev) {
            if ((*prev)->port == port) {
                l = *prev;
                *prev = l->next;
                break;
            }
            prev = &(*prev)->next;
        }
        tcp_lock_irqrestore(f);
    }
    if (!l) {
        // fall through to close stray SYN_RCVD sockets
    } else {
        done = l->completed_head;
        while (done) {
            next = done->accept_next;
            tcp_socket_close(done);
            done = next;
        }
        kfree(l);
    }

    sock = NULL;
    for (;;) {
        tcp_socket_t *cand = NULL;
        uint64_t f = tcp_lock_irqsave();
        sock = tcp_sockets;
        while (sock) {
            next = sock->next;
            if (sock->state == TCP_STATE_SYN_RCVD && sock->local_port == port) {
                cand = sock;
                break;
            }
            sock = next;
        }
        tcp_lock_irqrestore(f);
        if (!cand) break;
        tcp_socket_close(cand);
    }
}

int tcp_accept_pending(uint16_t port) {
    tcp_listener_t *l;

    l = tcp_find_listener(port);
    return l && l->completed_head ? 1 : 0;
}

tcp_socket_t *tcp_accept(uint16_t port) {
    tcp_listener_t *l;
    tcp_socket_t *sock;

    l = tcp_find_listener(port);
    if (!l || !l->completed_head) return NULL;
    sock = l->completed_head;
    l->completed_head = sock->accept_next;
    if (!l->completed_head) l->completed_tail = NULL;
    sock->accept_next = NULL;
    l->pending_count--;
    return sock;
}

static void tcp_listener_complete(uint16_t port, tcp_socket_t *sock) {
    tcp_listener_t *l;

    l = tcp_find_listener(port);
    if (!l) {
        tcp_socket_close(sock);
        return;
    }
    if (l->pending_count > __atomic_load_n(&l->backlog, __ATOMIC_RELAXED)) {
        tcp_socket_close(sock);
        return;
    }
    sock->accept_next = NULL;
    if (l->completed_tail) {
        l->completed_tail->accept_next = sock;
    } else {
        l->completed_head = sock;
    }
    l->completed_tail = sock;
}

static void tcp_drop_server_socket(tcp_socket_t *sock) {
    tcp_listener_t *l;

    l = tcp_find_listener(sock->local_port);
    if (l) l->pending_count--;
    tcp_socket_close(sock);
}

static int tcp_rx_data(tcp_socket_t *sock, uint32_t seq, uint8_t flags,
                       uint8_t *payload, uint64_t payload_len) {
    int32_t diff;

    if (payload_len > 0) {
        diff = (int32_t)(seq - sock->recv_next);
        if (diff > 0) {
            tcp_ooo_add(sock, seq, payload, payload_len);
            tcp_send_segment(sock, TCP_FLAG_ACK, NULL, 0);
            return 0;
        }
        if ((uint64_t)-(int64_t)diff >= payload_len) {
            tcp_send_segment(sock, TCP_FLAG_ACK, NULL, 0);
            return 0;
        }
        payload += -(int64_t)diff;
        payload_len -= -(int64_t)diff;
        seq = sock->recv_next;
        if (tcp_rx_append(sock, payload, payload_len) == payload_len)
            tcp_ooo_drain(sock);
    } else if (seq != sock->recv_next && !(flags & TCP_FLAG_FIN)) {
        tcp_send_segment(sock, TCP_FLAG_ACK, NULL, 0);
        return 0;
    }
    if (flags & TCP_FLAG_FIN) {
        if (seq + payload_len != sock->recv_next) {
            tcp_send_segment(sock, TCP_FLAG_ACK, NULL, 0);
            return 0;
        }
        sock->recv_next += 1;
    }
    if (payload_len > 0 || (flags & TCP_FLAG_FIN))
        tcp_send_segment(sock, TCP_FLAG_ACK, NULL, 0);
    return (flags & TCP_FLAG_FIN) != 0;
}

void tcp_receive(netif_t *netif, ipv4_addr_t src, ipv4_addr_t dest, uint8_t *data, uint64_t len) {
    tcp_header_t *tcp;
    uint16_t src_port;
    uint16_t dest_port;
    uint32_t seq;
    uint32_t ack;
    uint32_t saved_send;
    uint8_t flags;
    uint64_t header_len;
    uint8_t *payload;
    uint64_t payload_len;
    tcp_socket_t *sock;
    uint32_t window;
    int fin_acked;
    uint8_t previous_state;
    uint32_t previous_sequence;
    uint32_t previous_window;
    tcp_listener_t *listener;
    tcp_socket_t *server;
    tcp_timewait_t *tw;
    uint32_t isn;

    (void)dest;
    if (!netif || !data || len < sizeof(tcp_header_t)) return;

    tcp = (tcp_header_t *)data;
    src_port = ntohs(tcp->src_port);
    dest_port = ntohs(tcp->dest_port);
    seq = ntohl(tcp->seq_num);
    ack = ntohl(tcp->ack_num);
    flags = tcp->flags;
    header_len = ((tcp->data_offset >> 4) & 0x0F) * 4;

    if (header_len < 20 || header_len > len) return;

    payload = data + header_len;
    payload_len = len - header_len;

    sock = tcp_sockets;
    while (sock) {
        if (sock->local_port == dest_port &&
            sock->remote_port == src_port &&
            ipv4_eq(sock->remote_ip, src)) {
            break;
        }
        sock = sock->next;
    }

    if (!sock) {
        isn = tcp_new_isn(dest, dest_port, src, src_port);
        tw = tcp_timewait_find(dest_port, src, src_port);
        if (tw) {
            if ((flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) == TCP_FLAG_SYN &&
                SEQ_GT(seq, tw->recv_next)) {
                if (!SEQ_GT(isn, tw->send_next))
                    isn = tw->send_next + 64000;
                tcp_timewait_drop(tw);
            } else {
                if (!(flags & TCP_FLAG_RST) &&
                    ((flags & (TCP_FLAG_FIN | TCP_FLAG_SYN)) || payload_len))
                    tcp_timewait_ack(tw);
                if (flags & TCP_FLAG_FIN)
                    tw->expire = pit_get_ticks() + pit_ms_to_ticks(TCP_2MSL_MS);
                return;
            }
        }
        if ((flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) != TCP_FLAG_SYN)
            return;
        listener = tcp_find_listener(dest_port);
        if (!listener || listener->pending_count >=
            __atomic_load_n(&listener->backlog, __ATOMIC_RELAXED))
            return;
        server = tcp_socket_create();
        if (!server) return;
        server->netif = netif;
        server->local_port = dest_port;
        server->local_ip = dest;
        server->remote_ip = src;
        server->remote_port = src_port;
        server->recv_next = seq + 1;
        server->send_next = isn;
        server->send_una = server->send_next;
        server->recover = server->send_next;
        server->send_window = ntohs(tcp->window);
        tcp_syn_opts(server, data, header_len);
        server->state = TCP_STATE_SYN_RCVD;
        server->ka_last = pit_get_ticks();
        if (tcp_send_segment(server, TCP_FLAG_SYN | TCP_FLAG_ACK, NULL, 0) < 0) {
            tcp_socket_close(server);
            return;
        }
        listener->pending_count++;
        return;
    }

    window = (uint32_t)ntohs(tcp->window) <<
             ((flags & TCP_FLAG_SYN) || !sock->ws_ok ? 0 : sock->ws_shift);

    previous_state = sock->state;
    previous_sequence = sock->recv_next;
    previous_window = tcp_send_space(sock);
    switch (sock->state) {
        case TCP_STATE_SYN_SENT:
            if (flags & TCP_FLAG_RST) {
                sock->state = TCP_STATE_CLOSED;
                tcp_retx_queue_free(sock);
                break;
            }
            if ((flags & (TCP_FLAG_SYN | TCP_FLAG_ACK)) == (TCP_FLAG_SYN | TCP_FLAG_ACK)) {
                if (ack != sock->send_next) break;
                sock->recv_next = seq + 1;
                sock->send_una = ack;
                sock->send_window = window;
                tcp_syn_opts(sock, data, header_len);
                sock->state = TCP_STATE_ESTABLISHED;
                sock->ka_last = pit_get_ticks();
                sock->ka_probes = 0;
                tcp_send_segment(sock, TCP_FLAG_ACK, NULL, 0);
            }
            break;

        case TCP_STATE_SYN_RCVD:
            if (flags & TCP_FLAG_RST) {
                tcp_drop_server_socket(sock);
                return;
            }
            if (flags & TCP_FLAG_SYN) {
                sock->recv_next = seq + 1;
                sock->ka_last = pit_get_ticks();
                saved_send = sock->send_next;
                sock->send_next = sock->send_una;
                tcp_send_segment(sock, TCP_FLAG_SYN | TCP_FLAG_ACK, NULL, 0);
                sock->send_next = saved_send;
                break;
            }
            if ((flags & TCP_FLAG_ACK) && ack == sock->send_next) {
                sock->state = TCP_STATE_ESTABLISHED;
                sock->send_una = ack;
                sock->send_window = window;
                sock->ka_last = pit_get_ticks();
                sock->ka_probes = 0;
                tcp_listener_complete(sock->local_port, sock);
                descriptor_ready_notify_irq();
                return;
            }
            break;

        case TCP_STATE_ESTABLISHED:
        case TCP_STATE_FIN_WAIT1:
        case TCP_STATE_FIN_WAIT2:
        case TCP_STATE_CLOSING:
            if (flags & TCP_FLAG_RST) {
                sock->state = TCP_STATE_CLOSED;
                tcp_retx_queue_free(sock);
                break;
            }
            fin_acked = 0;
            if (flags & TCP_FLAG_ACK) {
                sock->last_ack_time = pit_get_ticks();
                sock->ka_last = sock->last_ack_time;
                sock->ka_probes = 0;
                tcp_ack(sock, ack, window, payload_len,
                        sock->sack_ok && header_len > 20 &&
                        tcp_parse_opts(sock, data + 20, header_len - 20,
                                       NULL, NULL));
                fin_acked = sock->state != TCP_STATE_ESTABLISHED &&
                            ack == sock->send_next;
            }
            if (sock->state == TCP_STATE_CLOSING) {
                if (fin_acked) {
                    sock->state = TCP_STATE_TIME_WAIT;
                    sock->tw_enter = pit_get_ticks();
                }
                break;
            }
            if (sock->state == TCP_STATE_FIN_WAIT1 && fin_acked)
                sock->state = TCP_STATE_FIN_WAIT2;
            if (!tcp_rx_data(sock, seq, flags, payload, payload_len)) break;
            __atomic_store_n(&sock->receive_eof, 1, __ATOMIC_RELEASE);
            if (sock->state == TCP_STATE_ESTABLISHED) {
                sock->state = TCP_STATE_CLOSE_WAIT;
            } else if (sock->state == TCP_STATE_FIN_WAIT1) {
                sock->state = TCP_STATE_CLOSING;
            } else {
                sock->state = TCP_STATE_TIME_WAIT;
                sock->tw_enter = pit_get_ticks();
            }
            break;

        case TCP_STATE_TIME_WAIT:
            if ((flags & (TCP_FLAG_FIN | TCP_FLAG_SYN)) || payload_len)
                tcp_send_segment(sock, TCP_FLAG_ACK, NULL, 0);
            if (flags & TCP_FLAG_FIN) sock->tw_enter = pit_get_ticks();
            break;

        case TCP_STATE_CLOSE_WAIT:
        case TCP_STATE_LAST_ACK:
            if (flags & TCP_FLAG_RST) {
                sock->state = TCP_STATE_CLOSED;
                tcp_retx_queue_free(sock);
                break;
            }
            if (flags & TCP_FLAG_ACK) {
                tcp_ack(sock, ack, window, payload_len,
                        sock->sack_ok && header_len > 20 &&
                        tcp_parse_opts(sock, data + 20, header_len - 20,
                                       NULL, NULL));
                if (sock->state == TCP_STATE_LAST_ACK && ack == sock->send_next)
                    sock->state = TCP_STATE_CLOSED;
            }
            break;

        default:
            break;
    }
    if (sock->state != previous_state || sock->recv_next != previous_sequence ||
        (!previous_window && tcp_send_space(sock)))
        descriptor_ready_notify_irq();
}

static uint64_t tcp_backoff(tcp_socket_t *sock, uint32_t retries) {
    uint64_t max;
    uint64_t t;

    max = pit_ms_to_ticks(TCP_RTO_MAX_MS);
    t = sock->retransmit_timeout;
    while (retries-- && t < max) t <<= 1;
    return t < max ? t : max;
}

void tcp_tick(void) {
    tcp_socket_t *sock;
    tcp_socket_t *next;
    tcp_retx_seg_t *seg;
    uint64_t now;
    uint64_t timeout_ticks;
    uint32_t saved_send_next;
    uint8_t probe;
    tcp_timewait_t *tw;
    tcp_timewait_t *tw_next;

    now = pit_get_ticks();
    for (tw = tcp_timewaits; tw; tw = tw_next) {
        tw_next = tw->next;
        if ((int64_t)(now - tw->expire) >= 0) tcp_timewait_drop(tw);
    }
    sock = tcp_sockets;
    while (sock) {
        next = sock->next;
        if (sock->state == TCP_STATE_TIME_WAIT) {
            if (now - sock->tw_enter > pit_ms_to_ticks(TCP_2MSL_MS))
                sock->state = TCP_STATE_CLOSED;
        }
        if (sock->state == TCP_STATE_SYN_RCVD &&
            now - sock->ka_last > pit_ms_to_ticks(30000)) {
            tcp_drop_server_socket(sock);
            sock = next;
            continue;
        }
        if (sock->state == TCP_STATE_SYN_SENT) {
            if (now - sock->ka_last > pit_ms_to_ticks(sock->user_timeout ?
                                                      sock->user_timeout : 60000)) {
                sock->state = TCP_STATE_CLOSED;
                tcp_retx_queue_free(sock);
            } else if (now - sock->ka_last >
                       pit_ms_to_ticks(1000)) {
                saved_send_next = sock->send_next;
                sock->send_next = sock->send_una;
                tcp_send_segment(sock, TCP_FLAG_SYN, NULL, 0);
                sock->send_next = saved_send_next;
                sock->ka_last = now;
                sock->ka_probes++;
            }
        }
        if (sock->state == TCP_STATE_ESTABLISHED && sock->keepalive) {
            if (now - sock->ka_last > pit_ms_to_ticks(sock->ka_probes ?
                                                      TCP_KEEPINTVL_MS :
                                                      TCP_KEEPIDLE_MS)) {
                if (sock->user_timeout &&
                    now - sock->last_ack_time > pit_ms_to_ticks(sock->user_timeout)) {
                    sock->state = TCP_STATE_CLOSED;
                    tcp_retx_queue_free(sock);
                } else if (sock->send_next != 0) {
                    sock->send_next--;
                    probe = 0;
                    tcp_send_segment(sock, TCP_FLAG_ACK | TCP_FLAG_PSH,
                                     &probe, 1);
                    sock->ka_last = now;
                    sock->ka_probes++;
                } else {
                    sock->ka_last = now;
                }
            }
        }
        if ((sock->state == TCP_STATE_ESTABLISHED ||
             sock->state == TCP_STATE_FIN_WAIT1 ||
             sock->state == TCP_STATE_CLOSE_WAIT ||
             sock->state == TCP_STATE_CLOSING ||
             sock->state == TCP_STATE_LAST_ACK) && sock->retx_head) {
            seg = sock->retx_head;
            timeout_ticks = tcp_backoff(sock, seg->retries);
            if (now - seg->send_time > timeout_ticks) {
                if ((sock->user_timeout &&
                     now - sock->last_ack_time > pit_ms_to_ticks(sock->user_timeout)) ||
                    seg->retries >= TCP_RETX_MAX_RETRIES) {
                    sock->state = TCP_STATE_CLOSED;
                    tcp_retx_queue_free(sock);
                } else {
                    sock->ssthresh = tcp_half_flight(sock);
                    sock->cwnd = sock->mss;
                    sock->dupacks = 0;
                    sock->in_recovery = 0;
                    sock->recover = sock->send_next;
                    for (seg = sock->retx_head; seg; seg = seg->next)
                        seg->sacked = 0;
                    tcp_retransmit(sock, sock->retx_head);
                }
            }
        }
        if ((sock->state == TCP_STATE_FIN_WAIT1 ||
             sock->state == TCP_STATE_CLOSING ||
             sock->state == TCP_STATE_LAST_ACK) && !sock->retx_head &&
            now - sock->fin_send_time > tcp_backoff(sock, sock->fin_retries)) {
            if ((sock->user_timeout &&
                 now - sock->fin_send_time > pit_ms_to_ticks(sock->user_timeout)) ||
                sock->fin_retries >= TCP_RETX_MAX_RETRIES) {
                sock->state = TCP_STATE_CLOSED;
            } else {
                sock->send_next = sock->send_una;
                tcp_send_segment(sock, TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
                sock->fin_send_time = now;
                sock->fin_retries++;
            }
        }
        sock = next;
    }
}
