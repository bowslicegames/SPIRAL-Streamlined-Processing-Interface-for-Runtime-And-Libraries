/* Spiral - IPv6, ICMPv6, neighbour discovery, UDP6 and TCP6
 *
 * The stage-1 loader embeds this kernel in the low 2 MiB identity window, so
 * every kilobyte of text counts.  Optimising this file for size keeps the
 * IPv6 transport well inside that budget without changing behaviour. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("Os")
#endif
#include "net6.h"
#include "firewall.h"
#include "net.h"
#include "net_internal.h"

#define ETH_IP6 0x86DD
#define IP6_HDR  40
#define ICMP6_RS 133
#define ICMP6_RA 134
#define ICMP6_NS 135
#define ICMP6_NA 136
#define ICMP6_ECHO_REQ 128
#define ICMP6_ECHO_REP 129

/* TCP over IPv6.  One segment may carry at most NET6_MSS bytes, and a
 * connection buffers NET6_TCP_RX bytes of in-order receive data. */
#define TCP6_FIN 0x01
#define TCP6_SYN 0x02
#define TCP6_RST 0x04
#define TCP6_PSH 0x08
#define TCP6_ACK 0x10
#define TCP6_MSS 1200
#define TCP6_RX  8192
#define TCP6_OOO 4

/* kernel.h has no timeout/reset errno yet; keep the Linux numbers local so
 * the socket API reports the same values the personas expect. */
#ifndef ETIMEDOUT
#define ETIMEDOUT 110
#endif
#ifndef ECONNRESET
#define ECONNRESET 104
#endif

enum {
    TCP6_CLOSED = 0,
    TCP6_LISTEN,
    TCP6_SYN_SENT,
    TCP6_SYN_RCVD,
    TCP6_ESTABLISHED,
    TCP6_FIN_WAIT,
    TCP6_CLOSE_WAIT,
    TCP6_LAST_ACK,
};

typedef struct __attribute__((packed)) {
    uint8_t  vtc;
    uint8_t  flow[3];
    uint16_t plen;
    uint8_t  next, hop;
    uint8_t  src[16], dst[16];
} ip6_hdr_t;

typedef struct __attribute__((packed)) {
    uint8_t  dst[6], src[6];
    uint16_t type;
} eth6_hdr_t;

typedef struct {
    bool used;
    uint16_t lport;
    uint8_t proto;                 /* 0 = UDP6, 1 = TCP6 */
    int qn;
    struct {
        uint16_t len, port;
        net6_addr_t src;
        uint8_t data[NET6_PAYLOAD];
    } q[3];

    /* TCP state.  A socket is either a UDP datagram endpoint (proto 0, the
     * original behaviour) or a TCP connection/listener. */
    uint8_t  tcp_state;
    net6_addr_t peer;
    uint16_t rport;
    uint32_t snd_una, snd_nxt, rcv_nxt, isn;
    bool     fin_sent, fin_rcvd, reset, refused, accepted, eof;
    uint8_t  retries;
    size_t   rx_len;               /* in-order bytes waiting for the app */
    uint8_t  rx[TCP6_RX];
    struct {
        bool     used;
        uint32_t seq;
        uint16_t len;
        uint8_t  data[TCP6_MSS];
    } ooo[TCP6_OOO];

    uint32_t rx_bytes, tx_bytes;
} sock6_t;

typedef struct {
    bool valid;
    net6_addr_t addr;
    uint8_t mac[6];
} nd_entry_t;

static net6_info_t info;
static sock6_t socks[NET6_MAX_SOCKETS];
static nd_entry_t nd[8];
static int nd_next;
static int input_depth;
static bool in_nd;
static uint16_t ping_id, ping_seq;
static bool ping_got;
static bool test_wire;

/* The self-test injects a synthetic L2 neighbour through this callback.  It
 * is not a hardware path: it lets ND, echo and UDP6 run against a peer when
 * the machine has no second host. */
typedef bool (*net6_tx_fn)(const uint8_t *frame, size_t len, void *ctx);
static net6_tx_fn test_tx;
static void *test_tx_ctx;
static bool net6_router_solicit(void);

static inline uint16_t be16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }

static uint32_t csum_add(uint32_t sum, const void *data, size_t len) {
    const uint8_t *p = data;
    while (len > 1) {
        sum += ((uint32_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len) sum += (uint32_t)p[0] << 8;
    return sum;
}

static uint16_t csum_fold(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)~sum;
}

static uint16_t l4_checksum(const uint8_t src[16], const uint8_t dst[16],
                            uint8_t next, const void *payload, size_t len) {
    uint32_t sum = csum_add(0, src, 16);
    sum = csum_add(sum, dst, 16);
    sum += (uint32_t)(len >> 16) + (uint32_t)(len & 0xFFFFu);
    sum += next;
    sum = csum_add(sum, payload, len);
    return csum_fold(sum);
}

bool net6_ready(void) { return info.ready; }
const net6_info_t *net6_info(void) { return &info; }

static bool addr_equal(const net6_addr_t *a, const net6_addr_t *b) {
    return memcmp(a->b, b->b, 16) == 0;
}

static bool addr_zero(const net6_addr_t *a) {
    for (int i = 0; i < 16; i++) if (a->b[i]) return false;
    return true;
}

bool net6_is_unspecified(const net6_addr_t *a) { return addr_zero(a); }

bool net6_is_loopback(const net6_addr_t *a) {
    for (int i = 0; i < 15; i++) if (a->b[i]) return false;
    return a->b[15] == 1;
}

static bool is_multicast(const net6_addr_t *a) { return a->b[0] == 0xFF; }

static bool is_linklocal(const net6_addr_t *a) {
    return a->b[0] == 0xFE && (a->b[1] & 0xC0) == 0x80;
}

/* One source rule for ping, UDP6 and the raw emitter: a loopback destination
 * always gets the loopback source, so a NIC cannot turn ::1 traffic into a
 * link-local packet.  Other destinations use the link-local source when the
 * link is up, and the loopback source only as the offline fallback. */
static bool is_global_unicast(const net6_addr_t *a) {
    return !net6_is_loopback(a) && !is_multicast(a) && !is_linklocal(a) &&
           !addr_zero(a);
}

static bool owns_addr(const net6_addr_t *a) {
    return addr_equal(a, &info.linklocal) || net6_is_loopback(a) ||
           (info.global_ready && addr_equal(a, &info.global));
}

static bool on_global_prefix(const net6_addr_t *a) {
    if (!info.global_ready || info.global_prefix > 128) return false;
    size_t bytes = info.global_prefix / 8;
    for (size_t i = 0; i < bytes; i++)
        if (a->b[i] != info.global.b[i]) return false;
    if (info.global_prefix % 8) {
        uint8_t mask = (uint8_t)(0xFFu << (8 - info.global_prefix % 8));
        if ((a->b[bytes] & mask) != (info.global.b[bytes] & mask)) return false;
    }
    return true;
}

/* One source rule for ping, UDP6 and the raw emitter: a loopback destination
 * always gets the loopback source; a global destination gets the global
 * address; link-local and multicast destinations use the link-local source.
 * The test radio counts as a link even without a hardware NIC. */
static const uint8_t *source_for(const net6_addr_t *dst) {
    if (net6_is_loopback(dst)) return info.loopback.b;
    if (is_global_unicast(dst) && info.global_ready) return info.global.b;
    if (info.link_ready || test_wire || !info.global_ready) return info.linklocal.b;
    return info.global.b;
}

static void set_linklocal(void) {
    memset(&info.linklocal, 0, sizeof info.linklocal);
    info.linklocal.b[0] = 0xFE;
    info.linklocal.b[1] = 0x80;
    const net_info_t *ni = net_info();
    info.linklocal.b[8] = ni->mac[0] ^ 0x02;
    info.linklocal.b[9] = ni->mac[1];
    info.linklocal.b[10] = ni->mac[2];
    info.linklocal.b[11] = 0xFF;
    info.linklocal.b[12] = 0xFE;
    info.linklocal.b[13] = ni->mac[3];
    info.linklocal.b[14] = ni->mac[4];
    info.linklocal.b[15] = ni->mac[5];
}

void net6_init(void) {
    memset(&info, 0, sizeof info);
    memset(socks, 0, sizeof socks);
    memset(nd, 0, sizeof nd);
    nd_next = 0;
    info.ready = true;
    info.loopback.b[15] = 1;
    info.link_ready = net_ready();
    set_linklocal();
    test_wire = false;
    test_tx = NULL;
    test_tx_ctx = NULL;
    if (info.link_ready) net6_router_solicit();
}

bool net6_parse(const char *s, net6_addr_t *out) {
    if (!s || !out) return false;
    uint16_t groups[8];
    int n = 0, dbl = -1;
    const char *p = s;
    if (*p == ':') {
        if (p[1] != ':') return false;
        dbl = 0;
        p += 2;
    }
    while (*p) {
        if (n >= 8) return false;
        const char *start = p;
        unsigned long v = 0;
        int digits = 0;
        while (*p && *p != ':') {
            int c = (unsigned char)*p;
            int h = c >= '0' && c <= '9' ? c - '0' :
                    c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                    c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (h < 0 || ++digits > 4) return false;
            v = (v << 4) | (unsigned long)h;
            p++;
        }
        if (p == start || v > 0xFFFF) return false;
        groups[n++] = (uint16_t)v;
        if (*p == ':') {
            p++;
            if (*p == ':') {
                if (dbl >= 0) return false;
                dbl = n;
                p++;
                if (!*p) break;
            } else if (!*p) return false;
        } else if (*p) return false;
    }
    if (dbl < 0 && n != 8) return false;
    if (dbl >= 0 && n >= 8) return false;
    memset(out, 0, sizeof *out);
    int at = 0;
    for (int i = 0; i < n; i++) {
        if (dbl >= 0 && i == dbl) at += (8 - n) * 2;
        out->b[at++] = (uint8_t)(groups[i] >> 8);
        out->b[at++] = (uint8_t)groups[i];
    }
    if (dbl >= 0 && dbl == n && at < 16) at = 16;
    return true;
}

static int hex_digit(int v) { return v < 10 ? '0' + v : 'a' + v - 10; }

void net6_format(char *buf, size_t cap, const net6_addr_t *addr) {
    if (!buf || !cap || !addr) return;
    uint16_t g[8];
    for (int i = 0; i < 8; i++) g[i] = (uint16_t)((addr->b[i * 2] << 8) | addr->b[i * 2 + 1]);
    int best = -1, bestlen = 0;
    for (int i = 0; i < 8; i++) {
        if (g[i]) continue;
        int j = i;
        while (j < 8 && !g[j]) j++;
        if (j - i > bestlen) { bestlen = j - i; best = i; }
        i = j - 1;
    }
    if (bestlen < 2) best = -1;
    char tmp[64];
    size_t o = 0;
    for (int i = 0; i < 8;) {
        if (i == best) {
            if (o == 0) tmp[o++] = ':';
            else if (tmp[o - 1] != ':') tmp[o++] = ':';
            tmp[o++] = ':';
            i += bestlen;
            if (i >= 8) break;
        } else {
            if (o && tmp[o - 1] != ':') tmp[o++] = ':';
            uint16_t v = g[i];
            if (v == 0) tmp[o++] = '0';
            else {
                char h[4];
                int hn = 0;
                while (v) { h[hn++] = (char)hex_digit(v & 0xF); v >>= 4; }
                while (hn) tmp[o++] = h[--hn];
            }
            i++;
        }
    }
    if (!o) tmp[o++] = ':';
    tmp[o] = 0;
    strncpy(buf, tmp, cap - 1);
    buf[cap - 1] = 0;
}

static bool emac(const net6_addr_t *a, uint8_t mac[6]) {
    if (!is_multicast(a)) return false;
    mac[0] = 0x33; mac[1] = 0x33;
    memcpy(mac + 2, a->b + 12, 4);
    return true;
}

static sock6_t *sock_get(int id) {
    if (id < 0 || id >= NET6_MAX_SOCKETS || !socks[id].used) return NULL;
    return &socks[id];
}

int net6_socket(void) {
    if (!info.ready) return -1;
    for (int i = 0; i < NET6_MAX_SOCKETS; i++) {
        if (!socks[i].used) {
            memset(&socks[i], 0, sizeof socks[i]);
            socks[i].used = true;
            return i;
        }
    }
    return -1;
}

void net6_close(int id) {
    if (id >= 0 && id < NET6_MAX_SOCKETS) memset(&socks[id], 0, sizeof socks[id]);
}

static bool port_taken(uint16_t port) {
    for (int i = 0; i < NET6_MAX_SOCKETS; i++)
        if (socks[i].used && socks[i].lport == port) return true;
    return false;
}

int net6_bind(int id, uint16_t port) {
    sock6_t *s = sock_get(id);
    if (!s || s->lport) return -1;
    if (!port) {
        for (int i = 0; i < 64; i++) {
            uint16_t p = (uint16_t)(49152u + (net_random() % 16000u));
            if (!port_taken(p)) { port = p; break; }
        }
        if (!port) return -1;
    }
    if (port_taken(port)) return -1;
    s->lport = port;
    return 0;
}

static bool emit_from(const uint8_t *src, const net6_addr_t *dst, uint8_t next,
                      uint8_t hop, const void *payload, size_t len,
                      const uint8_t *mac);
static bool emit(const net6_addr_t *dst, uint8_t next, uint8_t hop,
                 const void *payload, size_t len, const uint8_t *mac);

static bool resolve(const net6_addr_t *dst, uint8_t mac[6], uint32_t timeout_ms);

static bool emit_from(const uint8_t *src, const net6_addr_t *dst, uint8_t next,
                      uint8_t hop, const void *payload, size_t len,
                      const uint8_t *mac) {
    if (!dst || !payload || len + IP6_HDR > NET_FRAME_MAX) return false;
    uint16_t sport = 0, dport = 0;
    if ((next == 6 || next == 17) && len >= 4) {
        const uint8_t *p = payload;
        sport = (uint16_t)((p[0] << 8) | p[1]);
        dport = (uint16_t)((p[2] << 8) | p[3]);
    }
    if (!fw_check6(FW_DIR_OUT, next, sport, dport)) return false;
    static uint8_t pkt[NET_FRAME_MAX];
    size_t total = IP6_HDR + len;
    ip6_hdr_t *h = (ip6_hdr_t *)pkt;
    memset(h, 0, sizeof *h);
    h->vtc = 0x60;
    h->plen = be16((uint16_t)len);
    h->next = next;
    h->hop = hop;
    const net_info_t *ni = net_info();
    if (src) memcpy(h->src, src, 16);
    else memcpy(h->src, source_for(dst), 16);
    memcpy(h->dst, dst->b, 16);
    memcpy(pkt + IP6_HDR, payload, len);

    if (net6_is_loopback(dst) || owns_addr(dst)) {
        info.tx_packets++;
        info.tx_bytes += total;
        net6_input(ni->mac, pkt, total);
        return true;
    }
    if ((!info.link_ready && !test_wire) || !mac) return false;

    /* The IPv6 header starts after the 14-byte Ethernet header; shift it. */
    uint8_t frame[NET_FRAME_MAX];
    eth6_hdr_t *fh = (eth6_hdr_t *)frame;
    memcpy(fh->dst, mac, 6);
    memcpy(fh->src, ni->mac, 6);
    fh->type = be16(ETH_IP6);
    memcpy(frame + sizeof *fh, pkt, total);
    info.tx_packets++;
    info.tx_bytes += total;
    if (test_tx) return test_tx(frame, sizeof *fh + total, test_tx_ctx);
    return net_link_send(frame, sizeof *fh + total);
}

static bool emit(const net6_addr_t *dst, uint8_t next, uint8_t hop,
                 const void *payload, size_t len, const uint8_t *mac) {
    return emit_from(NULL, dst, next, hop, payload, len, mac);
}

/* RFC 4861 router solicitation: sent once when the link comes up, from the
 * link-local address to ff02::2.  The self-test peer answers it with an RA. */
static bool net6_router_solicit(void) {
    if (!info.link_ready && !test_wire) return false;
    if (info.global_ready || info.router_ready) return false;
    if (info.rs_tries >= 3) return false;
    net6_addr_t all_routers;
    if (!net6_parse("ff02::2", &all_routers)) return false;
    uint8_t mac[6];
    if (!emac(&all_routers, mac)) return false;
    uint8_t rs[16];
    memset(rs, 0, sizeof rs);
    rs[0] = ICMP6_RS;
    rs[8] = 1; rs[9] = 1;                /* source link-layer address */
    memcpy(rs + 10, net_info()->mac, 6);
    uint16_t c = l4_checksum(info.linklocal.b, all_routers.b, 58, rs, sizeof rs);
    rs[2] = (uint8_t)(c >> 8);
    rs[3] = (uint8_t)c;
    info.rs_tries++;
    info.rs_next_ms = arch_ticks_ms() + 1000;
    if (!emit_from(info.linklocal.b, &all_routers, 58, 255, rs, sizeof rs, mac))
        return false;
    info.rs_sent++;
    return true;
}

void net6_poll(void) {
    if (!info.ready || !info.link_ready) return;
    if (info.global_ready || info.router_ready || info.rs_tries >= 3) return;
    uint64_t now = arch_ticks_ms();
    if (info.rs_sent && now < info.rs_next_ms) return;
    net6_router_solicit();
}

static bool resolve(const net6_addr_t *dst, uint8_t mac[6], uint32_t timeout_ms) {
    if (owns_addr(dst)) {
        const net_info_t *ni = net_info();
        memcpy(mac, ni->mac, 6);
        return true;
    }
    if (is_multicast(dst)) return emac(dst, mac);
    if (is_global_unicast(dst)) {
        if (!info.global_ready) return false;
        if (!on_global_prefix(dst)) {
            if (!info.router_ready) return false;
            return resolve(&info.router, mac, timeout_ms);
        }
    }
    if (!info.link_ready && !test_wire) return false;
    for (int i = 0; i < 8; i++) {
        if (nd[i].valid && addr_equal(&nd[i].addr, dst)) {
            memcpy(mac, nd[i].mac, 6);
            info.nd_hits++;
            return true;
        }
    }
    if (in_nd) return false;
    in_nd = true;
    info.nd_misses++;
    bool ok = false;
    for (int attempt = 0; attempt < 3 && !ok; attempt++) {
        uint8_t ns[32];
        memset(ns, 0, sizeof ns);
        ns[0] = ICMP6_NS;
        ns[4] = 0x60;                       /* solicited-node multicast */
        memcpy(ns + 8, dst->b, 16);
        ns[24] = 2; ns[25] = 1;             /* target link-layer address */
        memcpy(ns + 26, net_info()->mac, 6);
        net6_addr_t sn;
        memset(&sn, 0, sizeof sn);
        sn.b[0] = 0xFF; sn.b[1] = 0x02;
        sn.b[11] = 0x01;
        sn.b[12] = 0xFF;
        sn.b[13] = dst->b[13];
        sn.b[14] = dst->b[14];
        sn.b[15] = dst->b[15];              /* ff02::1:ffXX:XXXX */
        const uint8_t *src = is_global_unicast(dst) && info.global_ready
                                 ? info.global.b : info.linklocal.b;
        uint16_t c = l4_checksum(src, sn.b, 58, ns, sizeof ns);
        ns[2] = (uint8_t)(c >> 8); ns[3] = (uint8_t)c;
        uint8_t mm[6];
        emac(&sn, mm);
        info.ns_sent++;
        emit_from(src, &sn, 58, 255, ns, sizeof ns, mm);
        uint64_t end = arch_ticks_ms() + (timeout_ms ? timeout_ms / 3 : 300);
        while (arch_ticks_ms() < end) {
            net_poll();
            for (int i = 0; i < 8; i++) {
                if (nd[i].valid && addr_equal(&nd[i].addr, dst)) {
                    memcpy(mac, nd[i].mac, 6);
                    info.nd_hits++;
                    ok = true;
                    break;
                }
            }
            if (ok) break;
            cpu_hlt();
        }
    }
    in_nd = false;
    return ok;
}

static bool send_udp6(sock6_t *s, const void *buf, size_t len,
                      const net6_addr_t *dst, uint16_t port) {
    if (!s || !dst || !port || len > NET6_PAYLOAD) return false;
    if (!s->lport && net6_bind((int)(s - socks), 0) < 0) return false;
    static uint8_t seg[sizeof(uint16_t) * 4 + NET6_PAYLOAD];
    uint8_t *p = seg;
    p[0] = (uint8_t)(s->lport >> 8); p[1] = (uint8_t)s->lport;
    p[2] = (uint8_t)(port >> 8); p[3] = (uint8_t)port;
    p[4] = (uint8_t)((len + 8) >> 8); p[5] = (uint8_t)(len + 8);
    p[6] = p[7] = 0;
    memcpy(seg + 8, buf, len);
    const uint8_t *src = source_for(dst);
    uint16_t c = l4_checksum(src, dst->b, 17, seg, len + 8);
    p[6] = (uint8_t)(c >> 8); p[7] = (uint8_t)c;
    uint8_t mac[6];
    if (!resolve(dst, mac, 700)) return false;
    if (!emit(dst, 17, 64, seg, len + 8, mac)) return false;
    s->tx_bytes += (uint32_t)len;
    return true;
}

int net6_sendto(int id, const void *buf, size_t len,
                const net6_addr_t *dst, uint16_t port) {
    sock6_t *s = sock_get(id);
    if (!s || !buf) return -1;
    if (!send_udp6(s, buf, len, dst, port)) return -1;
    return (int)len;
}

long net6_recvfrom(int id, void *buf, size_t len,
                   net6_addr_t *src, uint16_t *port, uint32_t timeout_ms) {
    sock6_t *s = sock_get(id);
    if (!s || !buf) return -1;
    uint64_t end = arch_ticks_ms() + timeout_ms;
    while (!s->qn && arch_ticks_ms() < end) {
        net_poll();
        cpu_hlt();
    }
    if (!s->qn) return -1;
    size_t n = s->q[0].len < len ? s->q[0].len : len;
    memcpy(buf, s->q[0].data, n);
    if (src) *src = s->q[0].src;
    if (port) *port = s->q[0].port;
    for (int i = 0; i + 1 < s->qn; i++) s->q[i] = s->q[i + 1];
    s->qn--;
    return (long)n;
}

/* ----------------------------------------------------------- TCP over IPv6 */

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* Serial-number comparison: valid while both sides are within 2^31. */
static int seq_cmp(uint32_t a, uint32_t b) { return (int32_t)(a - b); }

static sock6_t *tcp_sock(int id) {
    sock6_t *s = sock_get(id);
    return s && s->proto ? s : NULL;
}

/* Transmit one segment at an explicit sequence number.  The explicit form is
 * what retransmission uses: snd_nxt has already moved past the data. */
static bool tcp6_emit_at(sock6_t *s, uint32_t seq, uint8_t flags,
                         const void *data, size_t len) {
    if (!s || !s->rport || len > TCP6_MSS) return false;
    static uint8_t seg[20 + TCP6_MSS];
    memset(seg, 0, 20);
    seg[0] = (uint8_t)(s->lport >> 8);
    seg[1] = (uint8_t)s->lport;
    seg[2] = (uint8_t)(s->rport >> 8);
    seg[3] = (uint8_t)s->rport;
    put32(seg + 4, seq);
    put32(seg + 8, s->rcv_nxt);
    seg[12] = (uint8_t)(5u << 4);                 /* data offset 5, no options */
    seg[13] = flags;
    uint16_t wnd = (uint16_t)(TCP6_RX - s->rx_len);
    seg[14] = (uint8_t)(wnd >> 8);
    seg[15] = (uint8_t)wnd;
    if (len && data) memcpy(seg + 20, data, len);
    const uint8_t *src = source_for(&s->peer);
    uint16_t c = l4_checksum(src, s->peer.b, 6, seg, 20 + len);
    seg[16] = (uint8_t)(c >> 8);
    seg[17] = (uint8_t)c;
    uint8_t mac[6];
    if (!resolve(&s->peer, mac, 700)) return false;
    return emit_from(src, &s->peer, 6, 64, seg, 20 + len, mac);
}

static void tcp6_rst(const net6_addr_t *to, uint16_t to_port, uint16_t from_port,
                     uint32_t seq, uint32_t ack, bool with_ack) {
    uint8_t seg[20];
    memset(seg, 0, sizeof seg);
    seg[0] = (uint8_t)(from_port >> 8);
    seg[1] = (uint8_t)from_port;
    seg[2] = (uint8_t)(to_port >> 8);
    seg[3] = (uint8_t)to_port;
    put32(seg + 4, seq);
    put32(seg + 8, ack);
    seg[12] = (uint8_t)(5u << 4);
    seg[13] = (uint8_t)(TCP6_RST | (with_ack ? TCP6_ACK : 0));
    const uint8_t *src = source_for(to);
    uint16_t c = l4_checksum(src, to->b, 6, seg, sizeof seg);
    seg[16] = (uint8_t)(c >> 8);
    seg[17] = (uint8_t)c;
    uint8_t mac[6];
    if (!resolve(to, mac, 300)) return;
    emit_from(src, to, 6, 64, seg, sizeof seg, mac);
}

static void tcp6_rx_append(sock6_t *s, const uint8_t *data, size_t len) {
    if (len > TCP6_RX - s->rx_len) len = TCP6_RX - s->rx_len;
    if (!len) return;
    memcpy(s->rx + s->rx_len, data, len);
    s->rx_len += len;
    s->rx_bytes += (uint32_t)len;
}

/* Move buffered out-of-order segments into the receive stream as the gap
 * closes.  A buffer that never closes is bounded by TCP6_OOO. */
static void tcp6_drain_ooo(sock6_t *s) {
    bool progress = true;
    while (progress) {
        progress = false;
        for (int i = 0; i < TCP6_OOO; i++) {
            if (!s->ooo[i].used || s->ooo[i].seq != s->rcv_nxt) continue;
            tcp6_rx_append(s, s->ooo[i].data, s->ooo[i].len);
            s->rcv_nxt += s->ooo[i].len;
            s->ooo[i].used = false;
            progress = true;
        }
    }
}

static void tcp6_ooo_store(sock6_t *s, uint32_t seq, const uint8_t *data, size_t len) {
    if (len > TCP6_MSS) return;
    for (int i = 0; i < TCP6_OOO; i++) {
        if (s->ooo[i].used && s->ooo[i].seq == seq && s->ooo[i].len == len) return;
    }
    for (int i = 0; i < TCP6_OOO; i++) {
        if (!s->ooo[i].used) {
            s->ooo[i].used = true;
            s->ooo[i].seq = seq;
            s->ooo[i].len = (uint16_t)len;
            memcpy(s->ooo[i].data, data, len);
            return;
        }
    }
    /* No room: drop it.  The peer will retransmit after its own timeout. */
}

static void tcp6_data(sock6_t *s, uint32_t seq, const uint8_t *data, size_t len) {
    if (seq_cmp(seq, s->rcv_nxt) == 0) {
        tcp6_rx_append(s, data, len);
        s->rcv_nxt += (uint32_t)len;
        tcp6_drain_ooo(s);
    } else if (seq_cmp(seq, s->rcv_nxt) > 0) {
        tcp6_ooo_store(s, seq, data, len);
    } else {
        /* Retransmission or overlap: accept only the unseen suffix. */
        uint32_t skip = s->rcv_nxt - seq;
        if (skip < len) {
            tcp6_rx_append(s, data + skip, len - skip);
            s->rcv_nxt += (uint32_t)(len - skip);
            tcp6_drain_ooo(s);
        }
    }
    tcp6_emit_at(s, s->snd_nxt, TCP6_ACK, NULL, 0);
}

static void tcp6_input(const net6_addr_t *src, const net6_addr_t *dst,
                       const uint8_t *seg, size_t len) {
    UNUSED(dst);
    if (len < 20) return;
    uint16_t sport = (uint16_t)((seg[0] << 8) | seg[1]);
    uint16_t dport = (uint16_t)((seg[2] << 8) | seg[3]);
    uint32_t seq = be32(seg + 4);
    uint32_t ack = be32(seg + 8);
    uint8_t off = (uint8_t)(seg[12] >> 4);
    if (off < 5) return;
    size_t hlen = (size_t)off * 4;
    if (hlen > len) return;
    uint8_t flags = seg[13];
    if (l4_checksum(src->b, dst->b, 6, seg, len) != 0) return;
    const uint8_t *data = seg + hlen;
    size_t dlen = len - hlen;

    sock6_t *s = NULL;
    for (int i = 0; i < NET6_MAX_SOCKETS; i++) {
        sock6_t *c = &socks[i];
        if (!c->used || !c->proto) continue;
        if (c->lport == dport && c->rport == sport &&
            addr_equal(&c->peer, src) && c->tcp_state != TCP6_CLOSED) {
            s = c;
            break;
        }
    }

    if (!s) {
        if (!(flags & (TCP6_RST | TCP6_ACK))) {
            /* Nothing owns the port: refuse, as a real stack does. */
            uint32_t rst_ack = seq + (uint32_t)dlen +
                               ((flags & TCP6_SYN) ? 1u : 0u) +
                               ((flags & TCP6_FIN) ? 1u : 0u);
            tcp6_rst(src, sport, dport, 0, rst_ack, true);
        }
        return;
    }

    if (flags & TCP6_RST) {
        if (s->tcp_state == TCP6_SYN_SENT) s->refused = true;
        s->reset = true;
        s->tcp_state = TCP6_CLOSED;
        return;
    }

    if (s->tcp_state == TCP6_SYN_SENT) {
        if ((flags & (TCP6_SYN | TCP6_ACK)) == (TCP6_SYN | TCP6_ACK) &&
            ack == s->snd_nxt) {
            s->snd_una = ack;
            s->rcv_nxt = seq + 1;
            s->tcp_state = TCP6_ESTABLISHED;
            tcp6_emit_at(s, s->snd_nxt, TCP6_ACK, NULL, 0);
        }
        return;
    }

    if (flags & TCP6_ACK) {
        if (seq_cmp(ack, s->snd_una) > 0) s->snd_una = ack;
    } else if (s->tcp_state == TCP6_ESTABLISHED) {
        return;                      /* every established segment carries ACK */
    }

    if (dlen) tcp6_data(s, seq, data, dlen);

    if ((flags & TCP6_FIN) && !s->fin_rcvd) {
        uint32_t fin_seq = seq + (uint32_t)dlen;
        if (fin_seq == s->rcv_nxt) {
            s->rcv_nxt++;
            s->fin_rcvd = true;
            tcp6_emit_at(s, s->snd_nxt, TCP6_ACK, NULL, 0);
            if (s->tcp_state == TCP6_FIN_WAIT || s->tcp_state == TCP6_LAST_ACK)
                s->tcp_state = TCP6_CLOSED;
            else
                s->tcp_state = TCP6_CLOSE_WAIT;
        }
    }
}

int net6_tcp_socket(void) {
    int id = net6_socket();
    if (id < 0) return id;
    socks[id].proto = 1;
    socks[id].tcp_state = TCP6_CLOSED;
    return id;
}

int net6_connect(int id, const net6_addr_t *dst, uint16_t port, uint32_t timeout_ms) {
    sock6_t *s = tcp_sock(id);
    if (!s || !dst || !port) return -EINVAL;
    if (!s->lport && net6_bind(id, 0) < 0) return -EINVAL;
    s->peer = *dst;
    s->rport = port;
    s->isn = (uint32_t)net_random();
    s->snd_una = s->snd_nxt = s->isn;
    s->rcv_nxt = 0;
    s->tcp_state = TCP6_SYN_SENT;
    s->retries = 0;
    if (!tcp6_emit_at(s, s->isn, TCP6_SYN, NULL, 0)) return -ENETUNREACH;
    s->snd_nxt = s->isn + 1;

    uint64_t end = arch_ticks_ms() + (timeout_ms ? timeout_ms : 2000);
    uint32_t wait = 150;
    uint32_t next = arch_ticks_ms() + wait;
    while (arch_ticks_ms() < end) {
        net_poll();
        if (s->tcp_state == TCP6_ESTABLISHED) return 0;
        if (s->refused || s->reset) {
            s->tcp_state = TCP6_CLOSED;
            return -ECONNREFUSED;
        }
        if (seq_cmp(arch_ticks_ms(), next) >= 0) {
            if (s->retries >= 4) break;
            s->retries++;
            tcp6_emit_at(s, s->isn, TCP6_SYN, NULL, 0);
            wait = wait * 2 > 1000 ? 1000 : wait * 2;
            next = arch_ticks_ms() + wait;
        }
        cpu_hlt();
    }
    s->tcp_state = TCP6_CLOSED;
    return -ETIMEDOUT;
}

long net6_tcp_send(int id, const void *buf, size_t len) {
    sock6_t *s = tcp_sock(id);
    if (!s) return -ENOTCONN;
    if (s->tcp_state != TCP6_ESTABLISHED) return s->reset ? -ECONNRESET : -ENOTCONN;
    const uint8_t *p = buf;
    size_t sent = 0;
    while (sent < len) {
        size_t n = len - sent;
        if (n > TCP6_MSS) n = TCP6_MSS;
        uint32_t seq = s->snd_nxt;
        if (!tcp6_emit_at(s, seq, TCP6_PSH | TCP6_ACK, p + sent, n))
            return sent ? (long)sent : -ENETUNREACH;
        s->snd_nxt += (uint32_t)n;
        s->retries = 0;
        uint64_t end = arch_ticks_ms() + 1500;
        uint32_t wait = 150;
        uint32_t next = arch_ticks_ms() + wait;
        bool acked = false;
        while (arch_ticks_ms() < end) {
            net_poll();
            if (s->reset) return -ECONNRESET;
            if (seq_cmp(s->snd_una, s->snd_nxt) >= 0) { acked = true; break; }
            if (seq_cmp(arch_ticks_ms(), next) >= 0) {
                if (s->retries >= 5) break;
                s->retries++;
                tcp6_emit_at(s, seq, TCP6_PSH | TCP6_ACK, p + sent, n);
                wait = wait * 2 > 1000 ? 1000 : wait * 2;
                next = arch_ticks_ms() + wait;
            }
            cpu_hlt();
        }
        if (!acked) return sent ? (long)sent : -ETIMEDOUT;
        sent += n;
    }
    return (long)sent;
}

long net6_tcp_recv(int id, void *buf, size_t len, uint32_t timeout_ms) {
    sock6_t *s = tcp_sock(id);
    if (!s) return -ENOTCONN;
    uint64_t end = arch_ticks_ms() + timeout_ms;
    while (!s->rx_len && !s->eof && !s->reset && arch_ticks_ms() < end) {
        net_poll();
        cpu_hlt();
    }
    if (s->reset) return -ECONNRESET;
    if (!s->rx_len) {
        if (s->fin_rcvd) { s->eof = true; return 0; }
        return -ETIMEDOUT;
    }
    size_t n = s->rx_len < len ? s->rx_len : len;
    memcpy(buf, s->rx, n);
    memmove(s->rx, s->rx + n, s->rx_len - n);
    s->rx_len -= n;
    return (long)n;
}

int net6_tcp_close(int id) {
    sock6_t *s = tcp_sock(id);
    if (!s) return -ENOTCONN;
    if (s->tcp_state == TCP6_CLOSED) {
        s->tcp_state = TCP6_CLOSED;
        return 0;
    }
    if (!s->fin_sent) {
        tcp6_emit_at(s, s->snd_nxt, TCP6_FIN | TCP6_ACK, NULL, 0);
        s->snd_nxt++;
        s->fin_sent = true;
        if (s->tcp_state == TCP6_ESTABLISHED) s->tcp_state = TCP6_FIN_WAIT;
        else s->tcp_state = TCP6_LAST_ACK;
    }
    s->retries = 0;
    uint64_t end = arch_ticks_ms() + 1200;
    uint32_t wait = 150;
    uint32_t next = arch_ticks_ms() + wait;
    while (arch_ticks_ms() < end) {
        net_poll();
        if (s->fin_rcvd) { s->tcp_state = TCP6_CLOSED; return 0; }
        if (seq_cmp(arch_ticks_ms(), next) >= 0) {
            if (s->retries >= 4) break;
            s->retries++;
            tcp6_emit_at(s, s->snd_nxt - 1, TCP6_FIN | TCP6_ACK, NULL, 0);
            wait = wait * 2 > 1000 ? 1000 : wait * 2;
            next = arch_ticks_ms() + wait;
        }
        cpu_hlt();
    }
    s->tcp_state = TCP6_CLOSED;
    return -ETIMEDOUT;
}

static void udp6_input(const net6_addr_t *src, const net6_addr_t *dst,
                       const uint8_t *seg, size_t len) {
    if (len < 8) return;
    uint16_t sport = (uint16_t)((seg[0] << 8) | seg[1]);
    uint16_t dport = (uint16_t)((seg[2] << 8) | seg[3]);
    uint16_t ulen = (uint16_t)((seg[4] << 8) | seg[5]);
    if (ulen < 8 || ulen > len) return;
    if (l4_checksum(src->b, dst->b, 17, seg, ulen) != 0) return;
    for (int i = 0; i < NET6_MAX_SOCKETS; i++) {
        sock6_t *s = &socks[i];
        if (!s->used || s->lport != dport || s->qn >= 3) continue;
        size_t n = ulen - 8;
        if (n > NET6_PAYLOAD) n = NET6_PAYLOAD;
        s->q[s->qn].len = (uint16_t)n;
        s->q[s->qn].port = sport;
        s->q[s->qn].src = *src;
        memcpy(s->q[s->qn].data, seg + 8, n);
        s->qn++;
        s->rx_bytes += (uint32_t)n;
        return;
    }
}

static void cache_nd(const net6_addr_t *addr, const uint8_t mac[6]) {
    int slot = -1;
    for (int i = 0; i < 8; i++) {
        if (nd[i].valid && addr_equal(&nd[i].addr, addr)) { slot = i; break; }
        if (!nd[i].valid && slot < 0) slot = i;
    }
    if (slot < 0) { slot = nd_next; nd_next = (nd_next + 1) % 8; }
    nd[slot].valid = true;
    nd[slot].addr = *addr;
    memcpy(nd[slot].mac, mac, 6);
}

static void ra_input(const ip6_hdr_t *ip, const uint8_t *pkt, size_t len,
                     const uint8_t src_mac[6]) {
    if (len < 16) return;
    net6_addr_t router;
    memcpy(router.b, ip->src, 16);
    if (!is_linklocal(&router)) return;
    uint16_t lifetime = be16((uint16_t)(pkt[6] | ((uint16_t)pkt[7] << 8)));
    if (lifetime) {
        info.router = router;
        memcpy(info.router_mac, src_mac, 6);
        info.router_ready = true;
    } else if (info.router_ready && addr_equal(&router, &info.router)) {
        info.router_ready = false;
    }

    size_t off = 16;
    while (off + 2 <= len) {
        uint8_t type = pkt[off];
        size_t olen = pkt[off + 1];
        if (!olen) break;
        size_t bytes = olen * 8;
        if (off + bytes > len) break;
        if (type == 3 && bytes >= 32) {
            uint8_t plen = pkt[off + 2];
            uint8_t pflags = pkt[off + 3];
            if ((pflags & 0x40) && plen == 64) {
                memcpy(info.global.b, pkt + off + 16, 8);
                memcpy(info.global.b + 8, info.linklocal.b + 8, 8);
                info.global_prefix = 64;
                info.global_ready = true;
            }
        }
        off += bytes;
    }
    info.ra_received++;
}

static void icmp6_input(const uint8_t src_mac[6], const ip6_hdr_t *ip,
                        const uint8_t *pkt, size_t len) {
    if (len < 4) return;
    uint8_t type = pkt[0];
    net6_addr_t src, dst;
    memcpy(src.b, ip->src, 16);
    memcpy(dst.b, ip->dst, 16);
    if (l4_checksum(ip->src, ip->dst, 58, pkt, len) != 0) return;

    if (type == ICMP6_RA || type == ICMP6_NS || type == ICMP6_NA) {
        if (ip->hop != 255) return;      /* RFC 4861 requires Hop Limit 255 */
    }
    if (type == ICMP6_RA && len >= 16) {
        ra_input(ip, pkt, len, src_mac);
        return;
    }
    if (type == ICMP6_NS && len >= 24 && input_depth < 3) {
        net6_addr_t target;
        memcpy(target.b, pkt + 8, 16);
        if (!owns_addr(&target)) return;
        uint8_t na[32];
        memset(na, 0, sizeof na);
        na[0] = ICMP6_NA;
        na[4] = 0x60;                    /* solicited + override */
        memcpy(na + 8, target.b, 16);
        na[24] = 2; na[25] = 1;
        memcpy(na + 26, net_info()->mac, 6);
        uint16_t c = l4_checksum(target.b, ip->src, 58, na, sizeof na);
        na[2] = (uint8_t)(c >> 8); na[3] = (uint8_t)c;
        net6_addr_t to;
        memcpy(to.b, ip->src, 16);
        if (net6_is_unspecified(&to)) {
            memset(&to, 0, sizeof to);
            to.b[0] = 0xFF; to.b[1] = 0x02; to.b[15] = 1;
        }
        uint8_t mac[6];
        memcpy(mac, src_mac, 6);
        info.na_sent++;
        emit_from(target.b, &to, 58, 255, na, sizeof na, mac);
        return;
    }
    if (type == ICMP6_NA && len >= 24) {
        net6_addr_t target;
        memcpy(target.b, pkt + 8, 16);
        if (len >= 32 && pkt[24] == 2 && pkt[25] == 1) cache_nd(&target, pkt + 26);
        else cache_nd(&target, src_mac);
        return;
    }
    if (type == ICMP6_ECHO_REQ) {
        if (fw_icmp_blocked()) return;
        if (len < 8 || len > NET6_PAYLOAD) return;
        static uint8_t reply[NET6_PAYLOAD + 8];
        memcpy(reply, pkt, len);
        reply[0] = ICMP6_ECHO_REP;
        reply[2] = reply[3] = 0;
        uint16_t c = l4_checksum(ip->dst, ip->src, 58, reply, len);
        reply[2] = (uint8_t)(c >> 8);
        reply[3] = (uint8_t)c;
        net6_addr_t to;
        memcpy(to.b, ip->src, 16);
        uint8_t mac[6];
        if (!resolve(&to, mac, 0)) return;
        emit_from(owns_addr(&dst) ? dst.b : NULL, &to, 58, 64, reply, len, mac);
        return;
    }
    if (type == ICMP6_ECHO_REP && len >= 8) {
        uint16_t id = (uint16_t)((pkt[4] << 8) | pkt[5]);
        uint16_t seq = (uint16_t)((pkt[6] << 8) | pkt[7]);
        if (id == ping_id && seq == ping_seq) ping_got = true;
    }
}

void net6_input(const uint8_t src_mac[6], const uint8_t *pkt, size_t len) {
    if (!pkt || len < IP6_HDR) return;
    const ip6_hdr_t *ip = (const ip6_hdr_t *)pkt;
    if ((ip->vtc >> 4) != 6) return;
    size_t plen = be16(ip->plen);
    if (plen > len - IP6_HDR) return;
    net6_addr_t src, dst;
    memcpy(src.b, ip->src, 16);
    memcpy(dst.b, ip->dst, 16);
    if (!owns_addr(&dst) && !is_multicast(&dst)) return;
    const uint8_t *fw_payload = pkt + IP6_HDR;
    uint16_t fw_sport = 0, fw_dport = 0;
    if ((ip->next == 6 || ip->next == 17) && plen >= 4) {
        fw_sport = (uint16_t)((fw_payload[0] << 8) | fw_payload[1]);
        fw_dport = (uint16_t)((fw_payload[2] << 8) | fw_payload[3]);
    }
    if (!fw_check6(FW_DIR_IN, ip->next, fw_sport, fw_dport)) return;
    info.rx_packets++;
    info.rx_bytes += plen;
    if (input_depth >= 3) return;
    input_depth++;
    const uint8_t *payload = pkt + IP6_HDR;
    if (ip->next == 58) icmp6_input(src_mac, ip, payload, plen);
    else if (ip->next == 17) udp6_input(&src, &dst, payload, plen);
    else if (ip->next == 6) tcp6_input(&src, &dst, payload, plen);
    input_depth--;
}

int net6_ping(const char *address, int count, stream_t *out) {
    net6_addr_t dst;
    if (!net6_parse(address, &dst)) {
        if (out) stream_printf(out, "ping6: invalid IPv6 address '%s'\n", address);
        return -1;
    }
    if (count <= 0) count = 3;
    if (count > 10) count = 10;
    ping_id = (uint16_t)(net_random() & 0xFFFFu);
    int replies = 0;
    for (int i = 0; i < count; i++) {
        uint8_t pkt[8 + 24];
        memset(pkt, 0, sizeof pkt);
        pkt[0] = ICMP6_ECHO_REQ;
        pkt[4] = (uint8_t)(ping_id >> 8); pkt[5] = (uint8_t)ping_id;
        pkt[6] = (uint8_t)(i >> 8); pkt[7] = (uint8_t)i;
        for (size_t k = 8; k < sizeof pkt; k++) pkt[k] = (uint8_t)('a' + k % 23);
        const uint8_t *src = source_for(&dst);
        uint16_t c = l4_checksum(src, dst.b, 58, pkt, sizeof pkt);
        pkt[2] = (uint8_t)(c >> 8); pkt[3] = (uint8_t)c;
        ping_seq = (uint16_t)i;
        ping_got = false;
        uint8_t mac[6];
        if (!resolve(&dst, mac, 600)) {
            if (out) stream_printf(out, "ping6: cannot resolve %s\n", address);
            break;
        }
        if (!emit(&dst, 58, 64, pkt, sizeof pkt, mac)) break;
        uint64_t end = arch_ticks_ms() + 1200;
        while (arch_ticks_ms() < end && !ping_got) {
            net_poll();
            cpu_hlt();
        }
        if (ping_got) {
            replies++;
            if (out) stream_printf(out, "64 bytes from %s: icmp_seq=%d time=0ms\n",
                                   address, i);
        } else if (out) stream_printf(out, "request timeout for icmp_seq=%d\n", i);
    }
    if (out) stream_printf(out, "%d packets transmitted, %d received\n", count, replies);
    return replies;
}

void net6_status(stream_t *out) {
    char ll[64], global[64], router[64];
    net6_format(ll, sizeof ll, &info.linklocal);
    if (info.global_ready)
        net6_format(global, sizeof global, &info.global);
    else
        strcpy(global, "none");
    if (info.router_ready)
        net6_format(router, sizeof router, &info.router);
    else
        strcpy(router, "none");
    stream_printf(out, "ipv6: link-local %s%s\n", ll,
                  info.link_ready ? "" : " (no hardware link)");
    stream_printf(out, "  global %s", global);
    if (info.global_ready) stream_printf(out, "/%u", info.global_prefix);
    if (info.router_ready) stream_printf(out, ", router %s\n", router);
    else stream_printf(out, ", router none\n");
    int used = 0;
    for (int i = 0; i < NET6_MAX_SOCKETS; i++)
        if (socks[i].used && socks[i].lport) used++;
    stream_printf(out, "  loopback ::1, rs %lu ra %lu, udp6 %d bound, "
                  "rx %lu tx %lu, nd %lu hits / %lu misses\n",
                  (unsigned long)info.rs_sent, (unsigned long)info.ra_received,
                  used, (unsigned long)info.rx_packets,
                  (unsigned long)info.tx_packets,
                  (unsigned long)info.nd_hits, (unsigned long)info.nd_misses);
}

typedef struct {
    net6_addr_t linklocal, global, router;
    uint8_t mac[6], router_mac[6];
    int rs_seen, na_sent, echo_sent, udp_sent;
} net6_peer_t;

static net6_peer_t peer;

static void linklocal_from_mac(const uint8_t mac[6], net6_addr_t *out) {
    memset(out, 0, sizeof *out);
    out->b[0] = 0xFE;
    out->b[1] = 0x80;
    out->b[8] = mac[0] ^ 0x02;
    out->b[9] = mac[1];
    out->b[10] = mac[2];
    out->b[11] = 0xFF;
    out->b[12] = 0xFE;
    out->b[13] = mac[3];
    out->b[14] = mac[4];
    out->b[15] = mac[5];
}

static size_t test_ip6(uint8_t *pkt, size_t cap, const net6_addr_t *src,
                       const net6_addr_t *dst, uint8_t next,
                       const void *payload, size_t len) {
    if (!pkt || !src || !dst || cap < IP6_HDR + len || len > 0xFFFF) return 0;
    ip6_hdr_t *h = (ip6_hdr_t *)pkt;
    memset(h, 0, sizeof *h);
    h->vtc = 0x60;
    h->plen = be16((uint16_t)len);
    h->next = next;
    h->hop = 64;
    memcpy(h->src, src->b, 16);
    memcpy(h->dst, dst->b, 16);
    if (len) memcpy(pkt + IP6_HDR, payload, len);
    return IP6_HDR + len;
}

static bool test_deliver(const uint8_t *ip6, size_t len, const uint8_t mac[6]) {
    if (!ip6 || !mac) return false;
    net6_input(mac, ip6, len);
    return true;
}

static bool test_src_ok(const net6_addr_t *src) {
    return addr_equal(src, &info.linklocal) ||
           (info.global_ready && addr_equal(src, &info.global));
}

static bool test_in6(const eth6_hdr_t *eth, const ip6_hdr_t *ip,
                     size_t plen, const uint8_t *payload) {
    if ((ip->vtc >> 4) != 6 || plen < 8 || plen > NET6_PAYLOAD) return false;
    if (memcmp(eth->src, net_info()->mac, 6)) return false;
    if (l4_checksum(ip->src, ip->dst, ip->next, payload, plen) != 0) return false;
    return true;
}

static bool test_ra_packet(net6_peer_t *p) {
    uint8_t icmp[48];
    memset(icmp, 0, sizeof icmp);
    icmp[0] = ICMP6_RA;
    icmp[4] = 64;                         /* current hop limit */
    icmp[6] = 0x07;                       /* router lifetime 1800 s */
    icmp[7] = 0x08;
    icmp[16] = 3;                         /* prefix information */
    icmp[17] = 4;                         /* 32 bytes */
    icmp[18] = 64;                        /* prefix length */
    icmp[19] = 0xC0;                      /* on-link + autonomous */
    icmp[20] = 0xFF; icmp[21] = 0xFF;      /* valid lifetime */
    icmp[22] = 0xFF; icmp[23] = 0xFF;
    icmp[24] = 0xFF; icmp[25] = 0xFF;      /* preferred lifetime */
    icmp[26] = 0xFF; icmp[27] = 0xFF;
    static const uint8_t prefix[8] = { 0x20, 0x01, 0x0D, 0xB8, 0x00, 0x01, 0x00, 0x00 };
    memcpy(icmp + 32, prefix, sizeof prefix);
    net6_addr_t all_nodes;
    if (!net6_parse("ff02::1", &all_nodes)) return false;
    uint16_t c = l4_checksum(p->router.b, all_nodes.b, 58, icmp, sizeof icmp);
    icmp[2] = (uint8_t)(c >> 8);
    icmp[3] = (uint8_t)c;
    uint8_t pkt[NET_FRAME_MAX];
    size_t n = test_ip6(pkt, sizeof pkt, &p->router, &all_nodes, 58,
                        icmp, sizeof icmp);
    if (!n) return false;
    ((ip6_hdr_t *)pkt)->hop = 255;
    test_deliver(pkt, n, p->router_mac);
    return true;
}

static bool test_peer_tx(const uint8_t *frame, size_t len, void *ctx);

/* Negative ND tests: a bad Hop Limit or a non-link-local RA source must not
 * replace the already-installed SLAAC state. */
static bool test_bad_ra(uint8_t hop, bool linklocal_src) {
    net6_addr_t old_global, old_router;
    uint8_t old_prefix = info.global_prefix;
    bool old_global_ready = info.global_ready;
    bool old_router_ready = info.router_ready;
    memcpy(old_global.b, info.global.b, 16);
    memcpy(old_router.b, info.router.b, 16);

    uint8_t icmp[48];
    memset(icmp, 0, sizeof icmp);
    icmp[0] = ICMP6_RA;
    icmp[4] = 64;
    icmp[6] = 0x07; icmp[7] = 0x08;
    icmp[16] = 3; icmp[17] = 4;
    icmp[18] = 64; icmp[19] = 0xC0;
    icmp[20] = 0xFF; icmp[21] = 0xFF;
    icmp[22] = 0xFF; icmp[23] = 0xFF;
    icmp[24] = 0xFF; icmp[25] = 0xFF;
    icmp[26] = 0xFF; icmp[27] = 0xFF;
    static const uint8_t prefix[8] = { 0x20, 0x01, 0x0D, 0xB8, 0x00, 0x09, 0x00, 0x00 };
    memcpy(icmp + 32, prefix, sizeof prefix);
    net6_addr_t src, all_nodes;
    src = linklocal_src ? peer.router : info.global;
    if (!net6_parse("ff02::1", &all_nodes)) return false;
    uint16_t c = l4_checksum(src.b, all_nodes.b, 58, icmp, sizeof icmp);
    icmp[2] = (uint8_t)(c >> 8); icmp[3] = (uint8_t)c;
    uint8_t pkt[NET_FRAME_MAX];
    size_t n = test_ip6(pkt, sizeof pkt, &src, &all_nodes, 58,
                        icmp, sizeof icmp);
    if (!n) return false;
    ((ip6_hdr_t *)pkt)->hop = hop;
    test_deliver(pkt, n, peer.router_mac);
    return old_global_ready == info.global_ready &&
           old_router_ready == info.router_ready &&
           old_prefix == info.global_prefix &&
           addr_equal(&old_global, &info.global) &&
           addr_equal(&old_router, &info.router);
}

static bool test_bad_ns_hop(void) {
    net6_addr_t target, sn;
    target = peer.linklocal;
    memset(&sn, 0, sizeof sn);
    sn.b[0] = 0xFF; sn.b[1] = 0x02;
    sn.b[11] = 0x01; sn.b[12] = 0xFF;
    sn.b[13] = target.b[13];
    sn.b[14] = target.b[14];
    sn.b[15] = target.b[15];
    uint8_t ns[32];
    memset(ns, 0, sizeof ns);
    ns[0] = ICMP6_NS;
    ns[4] = 0x60;
    memcpy(ns + 8, target.b, 16);
    ns[24] = 2; ns[25] = 1;
    memcpy(ns + 26, net_info()->mac, 6);
    uint16_t c = l4_checksum(info.linklocal.b, sn.b, 58, ns, sizeof ns);
    ns[2] = (uint8_t)(c >> 8); ns[3] = (uint8_t)c;
    uint8_t pkt[NET_FRAME_MAX];
    size_t n = test_ip6(pkt, sizeof pkt, &info.linklocal, &sn, 58, ns, sizeof ns);
    if (!n) return false;
    uint8_t frame[NET_FRAME_MAX];
    eth6_hdr_t *eh = (eth6_hdr_t *)frame;
    if (!emac(&sn, eh->dst)) return false;
    memcpy(eh->src, net_info()->mac, 6);
    eh->type = be16(ETH_IP6);
    memcpy(frame + sizeof *eh, pkt, n);
    return !test_peer_tx(frame, sizeof *eh + n, &peer);
}

static bool test_bad_echo_mac(void) {
    uint8_t echo[8];
    memset(echo, 0, sizeof echo);
    echo[0] = ICMP6_ECHO_REQ;
    uint16_t c = l4_checksum(info.linklocal.b, peer.linklocal.b, 58, echo, sizeof echo);
    echo[2] = (uint8_t)(c >> 8); echo[3] = (uint8_t)c;
    uint8_t pkt[NET_FRAME_MAX];
    size_t n = test_ip6(pkt, sizeof pkt, &info.linklocal, &peer.linklocal,
                        58, echo, sizeof echo);
    if (!n) return false;
    uint8_t frame[NET_FRAME_MAX];
    eth6_hdr_t *eh = (eth6_hdr_t *)frame;
    memcpy(eh->dst, peer.router_mac, 6);   /* wrong: on-link peer needs peer.mac */
    memcpy(eh->src, net_info()->mac, 6);
    eh->type = be16(ETH_IP6);
    memcpy(frame + sizeof *eh, pkt, n);
    return !test_peer_tx(frame, sizeof *eh + n, &peer);
}

static bool test_tcp_peer(const ip6_hdr_t *ip, const uint8_t *seg, size_t len);

static bool test_peer_tx(const uint8_t *frame, size_t len, void *ctx) {
    net6_peer_t *p = ctx;
    if (!p || len < sizeof(eth6_hdr_t) + IP6_HDR) return false;
    const eth6_hdr_t *eth = (const eth6_hdr_t *)frame;
    if (be16(eth->type) != ETH_IP6) return true;
    const ip6_hdr_t *ip = (const ip6_hdr_t *)(frame + sizeof *eth);
    size_t plen = be16(ip->plen);
    if (plen > len - sizeof *eth - IP6_HDR) return false;
    const uint8_t *payload = frame + sizeof *eth + IP6_HDR;
    if (!test_in6(eth, ip, plen, payload)) return false;
    if (ip->next == 58 &&
        (payload[0] == ICMP6_RS || payload[0] == ICMP6_NS ||
         payload[0] == ICMP6_NA) && ip->hop != 255)
        return false;
    net6_addr_t src, dst;
    memcpy(src.b, ip->src, 16);
    memcpy(dst.b, ip->dst, 16);
    if (!test_src_ok(&src)) return false;
    uint8_t out[NET_FRAME_MAX];

    if (ip->next == 6) return test_tcp_peer(ip, payload, plen);

    if (ip->next == 58 && payload[0] == ICMP6_RS) {
        net6_addr_t all_routers;
        if (!net6_parse("ff02::2", &all_routers)) return false;
        if (!addr_equal(&dst, &all_routers) ||
            !addr_equal(&src, &info.linklocal))
            return false;
        uint8_t mcast[6];
        if (!emac(&all_routers, mcast) || memcmp(eth->dst, mcast, 6)) return false;
        if (!test_ra_packet(p)) return false;
        p->rs_seen++;
        return true;
    }
    if (ip->next == 58 && payload[0] == ICMP6_NS) {
        if (!is_multicast(&dst) || dst.b[11] != 0x01 || dst.b[12] != 0xFF)
            return false;
        if (plen < 32 || payload[24] != 2 || payload[25] != 1 ||
            memcmp(payload + 26, net_info()->mac, 6))
            return false;
        net6_addr_t target;
        memcpy(target.b, payload + 8, 16);
        const uint8_t *mac = NULL;
        if (addr_equal(&target, &p->linklocal) || addr_equal(&target, &p->global))
            mac = p->mac;
        else if (addr_equal(&target, &p->router))
            mac = p->router_mac;
        if (!mac) return true;
        uint8_t dmac[6];
        if (!emac(&dst, dmac) || memcmp(eth->dst, dmac, 6)) return false;
        uint8_t na[32];
        memset(na, 0, sizeof na);
        na[0] = ICMP6_NA;
        na[4] = 0x60;
        memcpy(na + 8, target.b, 16);
        na[24] = 2;
        na[25] = 1;
        memcpy(na + 26, mac, 6);
        uint16_t c = l4_checksum(target.b, src.b, 58, na, sizeof na);
        na[2] = (uint8_t)(c >> 8);
        na[3] = (uint8_t)c;
        size_t n = test_ip6(out, sizeof out, &target, &src, 58, na, sizeof na);
        if (!n) return false;
        ((ip6_hdr_t *)out)->hop = 255;
        p->na_sent++;
        return test_deliver(out, n, mac);
    }
    if (ip->next == 58 && payload[0] == ICMP6_ECHO_REQ) {
        net6_addr_t offlink;
        if (!net6_parse("2001:db8:2::2", &offlink)) return false;
        bool on_peer = addr_equal(&dst, &p->linklocal) ||
                       addr_equal(&dst, &p->global);
        if (!on_peer && !addr_equal(&dst, &offlink)) return false;
        if (on_peer && memcmp(eth->dst, p->mac, 6)) return false;
        if (!on_peer && memcmp(eth->dst, p->router_mac, 6)) return false;
        uint8_t reply[NET6_PAYLOAD + 8];
        if (plen > sizeof reply) return false;
        memcpy(reply, payload, plen);
        reply[0] = ICMP6_ECHO_REP;
        reply[2] = reply[3] = 0;
        uint16_t c = l4_checksum(dst.b, src.b, 58, reply, plen);
        reply[2] = (uint8_t)(c >> 8);
        reply[3] = (uint8_t)c;
        size_t n = test_ip6(out, sizeof out, &dst, &src, 58, reply, plen);
        if (!n) return false;
        p->echo_sent++;
        return test_deliver(out, n, p->mac);
    }
    if (ip->next == 17) {
        if (!addr_equal(&dst, &p->linklocal) || memcmp(eth->dst, p->mac, 6))
            return false;
        uint8_t reply[NET6_PAYLOAD + 8];
        if (plen > sizeof reply) return false;
        memcpy(reply, payload, plen);
        uint16_t sport = (uint16_t)((reply[0] << 8) | reply[1]);
        uint16_t dport = (uint16_t)((reply[2] << 8) | reply[3]);
        reply[0] = (uint8_t)(dport >> 8);
        reply[1] = (uint8_t)dport;
        reply[2] = (uint8_t)(sport >> 8);
        reply[3] = (uint8_t)sport;
        reply[6] = reply[7] = 0;
        uint16_t c = l4_checksum(dst.b, src.b, 17, reply, plen);
        reply[6] = (uint8_t)(c >> 8);
        reply[7] = (uint8_t)c;
        size_t n = test_ip6(out, sizeof out, &dst, &src, 17, reply, plen);
        if (!n) return false;
        p->udp_sent++;
        return test_deliver(out, n, p->mac);
    }
    return true;
}

static void test_peer_init(void) {
    memset(&peer, 0, sizeof peer);
    const uint8_t mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x02 };
    const uint8_t router_mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
    memcpy(peer.mac, mac, 6);
    memcpy(peer.router_mac, router_mac, 6);
    linklocal_from_mac(peer.mac, &peer.linklocal);
    linklocal_from_mac(peer.router_mac, &peer.router);
}

static bool test_ra(void) {
    return test_ra_packet(&peer) && info.global_ready &&
           info.global_prefix == 64 && info.router_ready;
}

static bool net6_external_selftest(void) {
    test_peer_init();
    test_wire = true;
    test_tx = test_peer_tx;
    test_tx_ctx = &peer;
    bool ok = true;

    if (!net6_router_solicit()) ok = false;
    if (peer.rs_seen < 1 || info.rs_sent < 1 || !info.global_ready)
        ok = false;

    char text[64];
    net6_format(text, sizeof text, &peer.linklocal);
    if (net6_ping(text, 1, NULL) != 1) ok = false;
    if (peer.na_sent < 1 || peer.echo_sent < 1) ok = false;

    int fd = net6_socket();
    if (fd < 0) ok = false;
    else {
        if (net6_bind(fd, 7788) < 0) ok = false;
        if (net6_sendto(fd, "udp6-peer", 9, &peer.linklocal, 7788) != 9)
            ok = false;
        char buf[16];
        net6_addr_t from;
        uint16_t port = 0;
        long n = net6_recvfrom(fd, buf, sizeof buf, &from, &port, 300);
        if (n != 9 || memcmp(buf, "udp6-peer", 9) || port != 7788 ||
            !addr_equal(&from, &peer.linklocal))
            ok = false;
        net6_close(fd);
    }

    if (!test_ra()) ok = false;
    memcpy(peer.global.b, info.global.b, 8);
    memcpy(peer.global.b + 8, peer.linklocal.b + 8, 8);
    if (!info.global_ready || info.global_prefix != 64 || !info.router_ready)
        ok = false;
    net6_format(text, sizeof text, &info.global);
    if (strncmp(text, "2001:db8:1:", 11)) ok = false;

    net6_format(text, sizeof text, &peer.global);
    if (net6_ping(text, 1, NULL) != 1) ok = false;
    if (net6_ping("2001:db8:2::2", 1, NULL) != 1) ok = false;
    if (!test_bad_ra(64, true)) ok = false;
    if (!test_bad_ra(255, false)) ok = false;
    if (!test_bad_ns_hop()) ok = false;
    if (!test_bad_echo_mac()) ok = false;

    test_wire = false;
    test_tx = NULL;
    test_tx_ctx = NULL;
    return ok;
}

bool net6_selftest(void) {
    net6_init();
    bool ok = true;
    net6_addr_t a, b;
    if (!net6_parse("::1", &a) || !net6_is_loopback(&a)) ok = false;
    if (!net6_parse("fe80::1", &b) || !is_linklocal(&b)) ok = false;
    if (net6_parse("1::2::3", &a)) ok = false;
    if (net6_parse("12345::1", &a)) ok = false;
    char text[64];
    net6_format(text, sizeof text, &b);
    if (strcmp(text, "fe80::1")) ok = false;
    if (net6_ping("::1", 1, NULL) != 1) ok = false;
    /* The link-local path is now always available: with no NIC it is a local
     * echo, and the external peer test below drives real ND on it. */
    {
        char ll[64];
        net6_format(ll, sizeof ll, &info.linklocal);
        if (net6_ping(ll, 1, NULL) != 1) ok = false;
    }

    int fd = net6_socket();
    if (fd < 0) ok = false;
    else {
        if (net6_bind(fd, 7777) < 0) ok = false;
        net6_addr_t lo;
        net6_parse("::1", &lo);
        if (net6_sendto(fd, "v6", 2, &lo, 7777) != 2) ok = false;
        char buf[8];
        net6_addr_t src;
        uint16_t port = 0;
        long n = net6_recvfrom(fd, buf, sizeof buf, &src, &port, 100);
        if (n != 2 || memcmp(buf, "v6", 2) || port != 7777 || !net6_is_loopback(&src))
            ok = false;
        net6_close(fd);
    }
    if (!net6_external_selftest()) ok = false;
    return ok;
}

/* ------------------------------------------------------- TCP6 test peer */
/* The peer is a scripted host on the synthetic link: it answers the real
 * segments the stack emits and injects the segments each case needs.  It is
 * not a second network stack, only enough TCP to prove the state machine. */
typedef struct {
    bool     listening;
    uint16_t lport;
    bool     have_cli, peer_fin;
    net6_addr_t cli;
    uint16_t cport;
    uint32_t isn, snd_nxt, rcv_nxt;
    int      drop_data, dropped, reset_after, data_segments;
    uint8_t  data[NET6_PAYLOAD];
    size_t   data_len;
} tcp_peer_t;

static tcp_peer_t tp;

static bool tcp_peer_at(const net6_addr_t *src, uint16_t sport,
                        const net6_addr_t *dst, uint16_t dport,
                        uint32_t seq, uint32_t ack, uint8_t flags,
                        const void *data, size_t len, const uint8_t mac[6]) {
    if (len > TCP6_MSS) return false;
    uint8_t seg[20 + TCP6_MSS];
    memset(seg, 0, 20);
    seg[0] = (uint8_t)(sport >> 8);
    seg[1] = (uint8_t)sport;
    seg[2] = (uint8_t)(dport >> 8);
    seg[3] = (uint8_t)dport;
    put32(seg + 4, seq);
    put32(seg + 8, ack);
    seg[12] = (uint8_t)(5u << 4);
    seg[13] = flags;
    seg[14] = 0x10;                       /* an 8 KiB window is enough here */
    if (len && data) memcpy(seg + 20, data, len);
    uint16_t c = l4_checksum(src->b, dst->b, 6, seg, 20 + len);
    seg[16] = (uint8_t)(c >> 8);
    seg[17] = (uint8_t)c;
    uint8_t pkt[NET_FRAME_MAX];
    size_t n = test_ip6(pkt, sizeof pkt, src, dst, 6, seg, 20 + len);
    if (!n) return false;
    return test_deliver(pkt, n, mac);
}

static bool tcp_peer_emit(uint32_t seq, uint8_t flags, const void *data, size_t len) {
    if (!tp.have_cli) return false;
    return tcp_peer_at(&peer.linklocal, tp.lport, &tp.cli, tp.cport,
                       seq, tp.rcv_nxt, flags, data, len, peer.mac);
}

static bool tcp_peer_send_at(uint32_t seq, const void *data, size_t len) {
    return tcp_peer_emit(seq, TCP6_ACK | TCP6_PSH, data, len);
}

static bool tcp_peer_send(const void *data, size_t len) {
    if (!tcp_peer_send_at(tp.snd_nxt, data, len)) return false;
    tp.snd_nxt += (uint32_t)len;
    return true;
}

static void tcp_peer_reset(uint16_t port) {
    memset(&tp, 0, sizeof tp);
    tp.listening = true;
    tp.lport = port;
}

static bool test_tcp_peer(const ip6_hdr_t *ip, const uint8_t *seg, size_t len) {
    if (len < 20) return true;
    uint16_t sport = (uint16_t)((seg[0] << 8) | seg[1]);
    uint16_t dport = (uint16_t)((seg[2] << 8) | seg[3]);
    uint32_t seq = be32(seg + 4);
    uint32_t ack = be32(seg + 8);
    uint8_t off = (uint8_t)(seg[12] >> 4);
    if (off < 5) return false;
    size_t hlen = (size_t)off * 4;
    if (hlen > len) return false;
    uint8_t flags = seg[13];
    const uint8_t *data = seg + hlen;
    size_t dlen = len - hlen;
    net6_addr_t src;
    memcpy(src.b, ip->src, 16);

    if (!tp.listening) return true;
    if (dport != tp.lport) {
        if (!(flags & TCP6_RST)) {
            /* No service on that port: refuse the handshake. */
            tcp_peer_at(&peer.linklocal, dport, &src, sport, ack, seq + 1,
                        TCP6_RST | TCP6_ACK, NULL, 0, peer.mac);
        }
        return true;
    }
    if (!tp.have_cli) {
        tp.cli = src;
        tp.cport = sport;
        tp.have_cli = true;
    }
    if (flags & TCP6_RST) return true;
    if (flags & TCP6_SYN) {
        tp.isn = 0x12340000u;
        tp.rcv_nxt = seq + 1;
        tp.snd_nxt = tp.isn + 1;
        return tcp_peer_emit(tp.isn, TCP6_SYN | TCP6_ACK, NULL, 0);
    }
    if (dlen) {
        if (tp.drop_data > 0) {
            tp.drop_data--;
            tp.dropped++;
            return true;              /* simulate a lost segment */
        }
        if (seq == tp.rcv_nxt) {
            if (dlen > sizeof tp.data) return false;
            memcpy(tp.data, data, dlen);
            tp.data_len = dlen;
            tp.rcv_nxt += (uint32_t)dlen;
            tp.data_segments++;
        }
        if (tp.reset_after > 0 && tp.data_segments >= tp.reset_after) {
            tp.reset_after = 0;
            return tcp_peer_emit(tp.snd_nxt, TCP6_RST | TCP6_ACK, NULL, 0);
        }
        if (!tcp_peer_emit(tp.snd_nxt, TCP6_ACK, NULL, 0)) return false;
    }
    if (flags & TCP6_FIN) {
        tp.rcv_nxt = seq + (uint32_t)dlen + 1;
        tcp_peer_emit(tp.snd_nxt, TCP6_ACK, NULL, 0);
        tcp_peer_emit(tp.snd_nxt, TCP6_FIN | TCP6_ACK, NULL, 0);
        tp.snd_nxt++;
        tp.peer_fin = true;
    }
    return true;
}

bool net6_tcp_selftest(void) {
    net6_init();
    test_peer_init();
    test_wire = true;
    test_tx = test_peer_tx;
    test_tx_ctx = &peer;
    /* Prime ND so every segment reaches the scripted peer directly; the ND
     * path itself is covered by the IPv6 self-test above. */
    cache_nd(&peer.linklocal, peer.mac);

    bool ok = true;
    char buf[64];

    /* 1. Handshake, client data, in-order peer data, duplicate and
     *    out-of-order delivery. */
    tcp_peer_reset(9000);
    int fd = net6_tcp_socket();
    if (fd < 0) {
        ok = false;
    } else {
        if (net6_connect(fd, &peer.linklocal, 9000, 1500) != 0) {
            ok = false;
        } else {
            if (net6_tcp_send(fd, "ping", 4) != 4) ok = false;
            if (tp.data_len != 4 || memcmp(tp.data, "ping", 4)) ok = false;

            if (!tcp_peer_send("pong", 4)) ok = false;
            long n = net6_tcp_recv(fd, buf, sizeof buf, 600);
            if (n != 4 || memcmp(buf, "pong", 4)) ok = false;

            uint32_t base = tp.snd_nxt;
            tcp_peer_send_at(base + 4, "BBB", 3);   /* gap first */
            tcp_peer_send_at(base, "AAAA", 4);      /* fills it */
            tp.snd_nxt = base + 7;
            n = net6_tcp_recv(fd, buf, sizeof buf, 600);
            if (n != 7 || memcmp(buf, "AAAABBB", 7)) ok = false;

            /* Replaying an old segment must not duplicate delivered data. */
            tcp_peer_send_at(base, "AAAABBB", 7);
            n = net6_tcp_recv(fd, buf, sizeof buf, 250);
            if (n != -ETIMEDOUT) ok = false;

            /* A dropped segment is retransmitted and then acknowledged. */
            tp.drop_data = 1;
            if (net6_tcp_send(fd, "retry", 5) != 5) ok = false;
            if (tp.dropped != 1 || tp.data_segments < 2) ok = false;
            if (tp.data_len != 5 || memcmp(tp.data, "retry", 5)) ok = false;

            if (net6_tcp_close(fd) != 0) ok = false;
            if (!tp.peer_fin) ok = false;
        }
        net6_close(fd);
    }

    /* 2. A connect to a closed port is refused with RST. */
    tcp_peer_reset(9000);
    int fd2 = net6_tcp_socket();
    if (fd2 < 0) {
        ok = false;
    } else {
        if (net6_connect(fd2, &peer.linklocal, 9001, 800) != -ECONNREFUSED)
            ok = false;
        net6_close(fd2);
    }

    /* 3. A reset in the middle of a stream surfaces as ECONNRESET. */
    tcp_peer_reset(9000);
    int fd3 = net6_tcp_socket();
    if (fd3 < 0) {
        ok = false;
    } else {
        if (net6_connect(fd3, &peer.linklocal, 9000, 1500) != 0) ok = false;
        else {
            if (net6_tcp_send(fd3, "a", 1) != 1) ok = false;
            tp.reset_after = 1;
            if (net6_tcp_send(fd3, "b", 1) != -ECONNRESET) ok = false;
            if (net6_tcp_recv(fd3, buf, sizeof buf, 250) != -ECONNRESET) ok = false;
        }
        net6_close(fd3);
    }

    test_wire = false;
    test_tx = NULL;
    test_tx_ctx = NULL;
    net6_init();
    return ok;
}
