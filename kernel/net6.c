/* Spiral - IPv6, ICMPv6, neighbour discovery and UDP6 */
#include "net6.h"
#include "net.h"
#include "net_internal.h"

#define ETH_IP6 0x86DD
#define IP6_HDR  40
#define ICMP6_NS 135
#define ICMP6_NA 136
#define ICMP6_ECHO_REQ 128
#define ICMP6_ECHO_REP 129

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
    int qn;
    struct {
        uint16_t len, port;
        net6_addr_t src;
        uint8_t data[NET6_PAYLOAD];
    } q[3];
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
    if (info.link_ready) set_linklocal();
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

static bool emit_from(const net6_addr_t *src, const net6_addr_t *dst, uint8_t next,
                      uint8_t hop, const void *payload, size_t len,
                      const uint8_t *mac);
static bool emit(const net6_addr_t *dst, uint8_t next, uint8_t hop,
                 const void *payload, size_t len, const uint8_t *mac);

static bool resolve(const net6_addr_t *dst, uint8_t mac[6], uint32_t timeout_ms);

static bool emit_from(const net6_addr_t *src, const net6_addr_t *dst, uint8_t next,
                      uint8_t hop, const void *payload, size_t len,
                      const uint8_t *mac) {
    if (!dst || !payload || len + IP6_HDR > NET_FRAME_MAX) return false;
    static uint8_t pkt[NET_FRAME_MAX];
    size_t total = IP6_HDR + len;
    ip6_hdr_t *h = (ip6_hdr_t *)pkt;
    memset(h, 0, sizeof *h);
    h->vtc = 0x60;
    h->plen = be16((uint16_t)len);
    h->next = next;
    h->hop = hop;
    const net_info_t *ni = net_info();
    if (src) memcpy(h->src, src->b, 16);
    else if (info.link_ready) memcpy(h->src, info.linklocal.b, 16);
    else if (net6_is_loopback(dst)) memcpy(h->src, info.loopback.b, 16);
    memcpy(h->dst, dst->b, 16);
    memcpy(pkt + IP6_HDR, payload, len);

    if (net6_is_loopback(dst) || addr_equal(dst, &info.linklocal)) {
        info.tx_packets++;
        info.tx_bytes += total;
        net6_input(ni->mac, pkt, total);
        return true;
    }
    if (!info.link_ready || !mac) return false;

    /* The IPv6 header starts after the 14-byte Ethernet header; shift it. */
    uint8_t frame[NET_FRAME_MAX];
    eth6_hdr_t *fh = (eth6_hdr_t *)frame;
    memcpy(fh->dst, mac, 6);
    memcpy(fh->src, ni->mac, 6);
    fh->type = be16(ETH_IP6);
    memcpy(frame + sizeof *fh, pkt, total);
    info.tx_packets++;
    info.tx_bytes += total;
    return net_link_send(frame, sizeof *fh + total);
}

static bool emit(const net6_addr_t *dst, uint8_t next, uint8_t hop,
                 const void *payload, size_t len, const uint8_t *mac) {
    return emit_from(NULL, dst, next, hop, payload, len, mac);
}

static bool resolve(const net6_addr_t *dst, uint8_t mac[6], uint32_t timeout_ms) {
    if (net6_is_loopback(dst) || addr_equal(dst, &info.linklocal)) {
        const net_info_t *ni = net_info();
        memcpy(mac, ni->mac, 6);
        return true;
    }
    if (is_multicast(dst)) return emac(dst, mac);
    if (!info.link_ready) return false;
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
        uint16_t c = l4_checksum(info.linklocal.b, dst->b, 58, ns, sizeof ns);
        ns[2] = (uint8_t)(c >> 8); ns[3] = (uint8_t)c;
        net6_addr_t sn;
        memset(&sn, 0, sizeof sn);
        sn.b[0] = 0xFF; sn.b[1] = 0x02;
        sn.b[11] = 0x01;
        sn.b[12] = 0xFF;
        sn.b[13] = dst->b[13];
        sn.b[14] = dst->b[14];
        sn.b[15] = dst->b[15];              /* ff02::1:ffXX:XXXX */
        uint8_t mm[6];
        emac(&sn, mm);
        info.ns_sent++;
        emit(&sn, 58, 255, ns, sizeof ns, mm);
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
    const uint8_t *src = info.link_ready ? info.linklocal.b : info.loopback.b;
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

static void icmp6_input(const uint8_t src_mac[6], const ip6_hdr_t *ip,
                        const uint8_t *pkt, size_t len) {
    if (len < 4) return;
    uint8_t type = pkt[0];
    net6_addr_t src, dst;
    memcpy(src.b, ip->src, 16);
    memcpy(dst.b, ip->dst, 16);
    if (l4_checksum(ip->src, ip->dst, 58, pkt, len) != 0) return;

    if (type == ICMP6_NS && len >= 24 && input_depth < 3) {
        net6_addr_t target;
        memcpy(target.b, pkt + 8, 16);
        if (!addr_equal(&target, &info.linklocal)) return;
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
        emit(&to, 58, 255, na, sizeof na, mac);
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
        if (net_info()->firewall_icmp) return;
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
        emit_from(net6_is_loopback(&dst) ? &dst : NULL, &to, 58, 64, reply, len, mac);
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
    if (!addr_equal(&dst, &info.linklocal) && !net6_is_loopback(&dst) &&
        !is_multicast(&dst)) return;
    info.rx_packets++;
    info.rx_bytes += plen;
    if (input_depth >= 3) return;
    input_depth++;
    const uint8_t *payload = pkt + IP6_HDR;
    if (ip->next == 58) icmp6_input(src_mac, ip, payload, plen);
    else if (ip->next == 17) udp6_input(&src, &dst, payload, plen);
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
        const uint8_t *src = info.link_ready ? info.linklocal.b : info.loopback.b;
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
    char ll[64];
    if (info.link_ready) net6_format(ll, sizeof ll, &info.linklocal);
    else strcpy(ll, "none");
    stream_printf(out, "ipv6: link-local %s%s\n", ll,
                  info.link_ready ? "" : " (no e1000)");
    stream_printf(out, "  loopback ::1, udp6 %d sockets, rx %lu tx %lu, nd %lu hits / %lu misses\n",
                  NET6_MAX_SOCKETS,
                  (unsigned long)info.rx_packets, (unsigned long)info.tx_packets,
                  (unsigned long)info.nd_hits, (unsigned long)info.nd_misses);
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
    return ok;
}
