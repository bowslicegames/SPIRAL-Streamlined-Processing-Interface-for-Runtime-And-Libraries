/* Spiral - UDP/TCP sockets, DHCP and DNS
 *
 * Sockets live in a fixed table.  A TCP connection keeps one 4 KiB receive
 * window and one 4 KiB transmit buffer and allows a single segment in flight:
 * stop-and-wait is slower than a full window, but it makes retransmission and
 * acknowledgement handling small enough to audit, which is the point here.
 *
 * DHCP and DNS are ordinary UDP clients built on the same table, so the
 * Network window can show every packet source the system has.
 */
#include "net_internal.h"

#define TCP_WINDOW   4096
#define TCP_MSS      1400
#define UDP_QUEUE    3
#define UDP_PAYLOAD  1472

#define TF_FIN 0x01
#define TF_SYN 0x02
#define TF_RST 0x04
#define TF_PSH 0x08
#define TF_ACK 0x10
#define TF_URG 0x20

typedef struct __attribute__((packed)) {
    uint16_t sport, dport, len, csum;
} udp_hdr_t;

typedef struct __attribute__((packed)) {
    uint16_t sport, dport;
    uint32_t seq, ack;
    uint8_t  off, flags;
    uint16_t win, csum, urg;
} tcp_hdr_t;

typedef struct {
    bool     used;
    uint8_t  type;          /* NET_TCP or NET_UDP */
    uint8_t  state;         /* TCP_* */
    uint16_t lport, rport;
    uint8_t  rip[4];
    int      parent;        /* listener that created this child, or -1 */
    int      accept_q[2];
    int      accept_n;
    /* TCP */
    uint32_t snd_una, snd_nxt, rcv_nxt, snd_wnd, iss;
    uint16_t mss;
    uint8_t  rx[TCP_WINDOW];
    uint16_t rx_len;
    uint8_t  tx[TCP_WINDOW];
    uint16_t tx_len;
    bool     in_flight;
    uint8_t  flight_flags;
    uint16_t flight_len;
    uint32_t flight_seq;
    uint64_t last_tx;
    int      retries;
    bool     peer_closed;
    /* UDP */
    struct {
        uint16_t len, sport;
        uint8_t  src[4];
        uint8_t  data[UDP_PAYLOAD];
    } q[UDP_QUEUE];
    int      qn;
    uint32_t rx_bytes, tx_bytes;
    uint8_t  fw_peer[4];       /* last UDP destination, for inbound firewall */
    uint16_t fw_port;
    bool     fw_have;
} sock_t;

static sock_t socks[NET_MAX_SOCKETS];
static uint8_t tcp_seg[NET_MTU];
static uint8_t udp_seg[sizeof(udp_hdr_t) + UDP_PAYLOAD];

static bool tcp_send_new(sock_t *s, uint8_t flags, const uint8_t *data, size_t len);

static inline uint16_t be16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
static inline uint32_t be32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
}

static sock_t *sock_get(int id) {
    if (id < 0 || id >= NET_MAX_SOCKETS) return NULL;
    return socks[id].used ? &socks[id] : NULL;
}

static void sock_sleep(uint32_t ms) {
    bool off = !(cpu_flags() & 0x200);
    if (off) cpu_sti();
    uint64_t end = arch_ticks_ms() + ms;
    while (arch_ticks_ms() < end) {
        net_poll();
        cpu_hlt();
    }
    if (off) cpu_cli();
}

void net_sock_shutdown(void) {
    memset(socks, 0, sizeof socks);
}

static bool port_taken(uint8_t type, uint16_t port) {
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        sock_t *s = &socks[i];
        if (!s->used || s->type != type || s->parent >= 0) continue;
        if (s->lport == port) return true;
    }
    return false;
}

static int sock_alloc(uint8_t type) {
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        if (!socks[i].used) {
            memset(&socks[i], 0, sizeof socks[i]);
            socks[i].used = true;
            socks[i].type = type;
            socks[i].state = TCP_CLOSED;
            socks[i].parent = -1;
            socks[i].mss = TCP_MSS;
            return i;
        }
    }
    return -1;
}

static void sock_drop(sock_t *s) {
    if (!s || !s->used) return;
    int id = (int)(s - socks);
    if (s->parent >= 0) {
        sock_t *p = sock_get(s->parent);
        if (p) {
            for (int i = 0; i < p->accept_n; i++) {
                if (p->accept_q[i] == id) {
                    for (int k = i; k + 1 < p->accept_n; k++)
                        p->accept_q[k] = p->accept_q[k + 1];
                    p->accept_n--;
                    break;
                }
            }
        }
    }
    memset(s, 0, sizeof *s);
}

int net_socket(net_sock_type type) {
    if (!net_ready()) return -1;
    if (type != NET_TCP && type != NET_UDP) return -1;
    return sock_alloc((uint8_t)type);
}

void net_close(int id) {
    sock_t *s = sock_get(id);
    if (!s) return;
    if (s->type == NET_TCP && s->state == TCP_LISTEN) {
        for (int i = 0; i < NET_MAX_SOCKETS; i++)
            if (socks[i].used && socks[i].parent == id) sock_drop(&socks[i]);
        sock_drop(s);
        return;
    }
    if (s->type == NET_TCP && (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT)) {
        uint64_t end = arch_ticks_ms() + 500;
        while (s->tx_len && arch_ticks_ms() < end) sock_sleep(5);
        s->state = s->state == TCP_ESTABLISHED ? TCP_FIN_WAIT : TCP_LAST_ACK;
        if (!s->in_flight) tcp_send_new(s, TF_FIN | TF_ACK, NULL, 0);
        end = arch_ticks_ms() + 800;
        while (s->used && arch_ticks_ms() < end) sock_sleep(5);
    }
    sock_drop(s);
}

/* Half-close without dropping the descriptor: the peer still sees FIN and the
 * caller can keep reading until it closes the socket itself. */
int net_shutdown(int id, int how) {
    sock_t *s = sock_get(id);
    if (!s || s->type != NET_TCP) return -1;
    if (how == 0) return 0;                 /* read side: nothing to stop */
    if (s->state != TCP_ESTABLISHED && s->state != TCP_CLOSE_WAIT) return -1;
    /* Let the data segment in flight finish before the FIN, otherwise the
     * FIN would be skipped and the state would close without telling the
     * peer. */
    uint64_t end = arch_ticks_ms() + 500;
    while (s->in_flight && s->used && arch_ticks_ms() < end) sock_sleep(5);
    if (!s->used) return 0;
    if (s->in_flight) return -1;   /* never abandon unacknowledged data */
    if (!tcp_send_new(s, TF_FIN, NULL, 0)) return -1;
    s->state = s->state == TCP_ESTABLISHED ? TCP_FIN_WAIT : TCP_LAST_ACK;
    return 0;
}

int net_bind(int id, uint16_t port) {
    sock_t *s = sock_get(id);
    if (!s) return -1;
    if (s->lport) return -1;
    if (port == 0) {
        for (int tries = 0; tries < 64; tries++) {
            uint16_t p = (uint16_t)(49152u + (net_random() % 16000u));
            if (!port_taken(s->type, p)) { port = p; break; }
        }
        if (!port) return -1;
    }
    if (port_taken(s->type, port)) return -1;
    s->lport = port;
    return 0;
}

int net_listen(int id) {
    sock_t *s = sock_get(id);
    if (!s || s->type != NET_TCP || !s->lport) return -1;
    s->state = TCP_LISTEN;
    s->accept_n = 0;
    return 0;
}

int net_local_port(int id) {
    sock_t *s = sock_get(id);
    return s ? s->lport : -1;
}

int net_socket_type(int id) {
    sock_t *s = sock_get(id);
    return s ? s->type : -1;
}

bool net_socket_alive(int id) {
    return sock_get(id) != NULL;
}

/* ------------------------------------------------------------------- TCP I/O */

static bool tcp_emit(sock_t *s, uint32_t seq, uint8_t flags,
                     const uint8_t *data, size_t len) {
    if (!s->rip[0] && !s->rip[1] && !s->rip[2] && !s->rip[3]) return false;
    if (len > TCP_MSS) return false;
    tcp_hdr_t *h = (tcp_hdr_t *)tcp_seg;
    memset(h, 0, sizeof *h);
    h->sport = be16(s->lport);
    h->dport = be16(s->rport);
    h->seq = be32(seq);
    h->ack = be32(s->rcv_nxt);
    h->off = 5 << 4;
    h->flags = flags;
    h->win = be16((uint16_t)(TCP_WINDOW - s->rx_len));
    if (!(flags & TF_SYN)) h->flags |= TF_ACK;
    size_t n = sizeof *h + len;
    if (len) memcpy(tcp_seg + sizeof *h, data, len);
    h->csum = 0;
    h->csum = be16(net_l4_checksum(net_info()->ip, s->rip, NET_PROTO_TCP, tcp_seg, n));
    if (!net_ip_send(NET_PROTO_TCP, s->rip, tcp_seg, n)) return false;
    s->tx_bytes += (uint32_t)len;
    return true;
}

static bool tcp_send_new(sock_t *s, uint8_t flags, const uint8_t *data, size_t len) {
    uint32_t seq = s->snd_nxt;
    if (!tcp_emit(s, seq, flags, data, len)) return false;
    s->flight_seq = seq;
    s->flight_flags = (uint8_t)(flags & (TF_SYN | TF_FIN));
    s->flight_len = (uint16_t)len;
    s->in_flight = true;
    s->last_tx = arch_ticks_ms();
    s->retries = 0;
    s->snd_nxt += (uint32_t)len;
    if (flags & TF_SYN) s->snd_nxt++;
    if (flags & TF_FIN) s->snd_nxt++;
    return true;
}

static sock_t *tcp_match(const uint8_t src[4], uint16_t sport, uint16_t dport) {
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        sock_t *s = &socks[i];
        if (!s->used || s->type != NET_TCP) continue;
        if (s->state == TCP_LISTEN || s->state == TCP_CLOSED) continue;
        if (s->lport != dport || s->rport != sport) continue;
        if (memcmp(s->rip, src, 4)) continue;
        return s;
    }
    return NULL;
}

static sock_t *tcp_listener(uint16_t port) {
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        sock_t *s = &socks[i];
        if (s->used && s->type == NET_TCP && s->state == TCP_LISTEN && s->lport == port)
            return s;
    }
    return NULL;
}

static void tcp_reset(const uint8_t src[4], uint16_t sport, uint16_t dport,
                      uint32_t seq, uint32_t ack, uint8_t flags) {
    static uint8_t seg[sizeof(tcp_hdr_t)];
    tcp_hdr_t *h = (tcp_hdr_t *)seg;
    memset(h, 0, sizeof *h);
    h->sport = be16(sport);
    h->dport = be16(dport);
    h->seq = be32(seq);
    h->ack = be32(ack);
    h->off = 5 << 4;
    h->flags = (uint8_t)(flags | TF_RST | TF_ACK);
    h->csum = 0;
    h->csum = be16(net_l4_checksum(net_info()->ip, src, NET_PROTO_TCP, seg, sizeof *h));
    net_ip_send(NET_PROTO_TCP, src, seg, sizeof *h);
}

void net_tcp_input(const uint8_t src[4], const void *packet, size_t len) {
    if (len < sizeof(tcp_hdr_t)) return;
    const tcp_hdr_t *h = (const tcp_hdr_t *)packet;
    size_t hlen = (size_t)(h->off >> 4) * 4;
    if (hlen < sizeof *h || hlen > len) return;
    if (net_l4_checksum(src, net_info()->ip, NET_PROTO_TCP, packet, len) != 0) {
        return;
    }
    uint16_t sport = be16(h->sport), dport = be16(h->dport);
    uint32_t seq = be32(h->seq), ack = be32(h->ack);
    uint8_t flags = h->flags;
    const uint8_t *payload = (const uint8_t *)packet + hlen;
    size_t plen = len - hlen;

    sock_t *s = tcp_match(src, sport, dport);
    if (!s) {
        /* Never answer a reset.  A reset sent to our own loopback address
         * would bounce back and forth forever, so those are dropped too. */
        if (flags & TF_RST) return;
        if ((flags & TF_SYN) && !(flags & TF_ACK)) {
            if (net_info()->firewall_in) return;
            sock_t *l = tcp_listener(dport);
            if (!l) {
                tcp_reset(src, sport, dport, 0, seq + 1, TF_ACK);
                return;
            }
            int id = sock_alloc(NET_TCP);
            if (id < 0) return;
            sock_t *c = &socks[id];
            c->lport = dport;
            c->rport = sport;
            memcpy(c->rip, src, 4);
            c->iss = net_random();
            c->snd_una = c->snd_nxt = c->iss;
            c->rcv_nxt = seq + 1;
            c->snd_wnd = be16(h->win);
            c->parent = (int)(l - socks);
            c->state = TCP_SYN_RCVD;
            if (!tcp_send_new(c, TF_SYN | TF_ACK, NULL, 0)) sock_drop(c);
            return;
        }
        if (!net_info()->firewall_in)
            tcp_reset(src, sport, dport, ack, seq + (uint32_t)plen +
                      ((flags & TF_SYN) ? 1u : 0u), TF_ACK);
        return;
    }

    if (flags & TF_RST) { sock_drop(s); return; }

    if ((flags & TF_SYN) && s->state == TCP_SYN_SENT) {
        s->rcv_nxt = seq + 1;
        s->snd_una = ack;
        if (ack == s->snd_nxt) { s->in_flight = false; s->tx_len = 0; }
        s->snd_wnd = be16(h->win);
        s->state = TCP_ESTABLISHED;
        tcp_emit(s, s->snd_nxt, TF_ACK, NULL, 0);
        return;
    }

    if (flags & TF_ACK) {
        if (ack > s->snd_una && ack <= s->snd_nxt) {
            s->snd_una = ack;
            if (ack == s->snd_nxt) {
                s->in_flight = false;
                s->tx_len = 0;
                s->retries = 0;
            }
            s->snd_wnd = be16(h->win);
            if (s->state == TCP_SYN_RCVD) {
                s->state = TCP_ESTABLISHED;
                sock_t *l = sock_get(s->parent);
                if (l && l->accept_n < 2) {
                    l->accept_q[l->accept_n++] = (int)(s - socks);
                } else {
                    sock_drop(s);
                    return;
                }
            }
            if ((s->state == TCP_FIN_WAIT || s->state == TCP_LAST_ACK) &&
                ack >= s->snd_nxt) {
                sock_drop(s);
                return;
            }
        }
    }

    if (plen) {
        if (seq == s->rcv_nxt && plen <= TCP_WINDOW - s->rx_len) {
            memcpy(s->rx + s->rx_len, payload, plen);
            s->rx_len = (uint16_t)(s->rx_len + plen);
            s->rcv_nxt += (uint32_t)plen;
            s->rx_bytes += (uint32_t)plen;
            s->peer_closed = false;
            tcp_emit(s, s->snd_nxt, TF_ACK, NULL, 0);
        } else {
            tcp_emit(s, s->snd_nxt, TF_ACK, NULL, 0);
        }
    }

    if (flags & TF_FIN) {
        if (seq + plen == s->rcv_nxt) {
            s->rcv_nxt++;
            s->peer_closed = true;
            tcp_emit(s, s->snd_nxt, TF_ACK, NULL, 0);
            if (s->state == TCP_ESTABLISHED) s->state = TCP_CLOSE_WAIT;
            else if (s->state == TCP_FIN_WAIT) { sock_drop(s); return; }
        }
    }
}

static void tcp_timer(void) {
    uint64_t now = arch_ticks_ms();
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        sock_t *s = &socks[i];
        if (!s->used || s->type != NET_TCP) continue;
        if (s->state == TCP_LISTEN || s->state == TCP_CLOSED) continue;
        if (!s->in_flight) continue;
        if (now - s->last_tx < 300) continue;
        if (++s->retries > 6) { sock_drop(s); continue; }
        uint8_t f = s->flight_flags;
        if (s->state != TCP_SYN_SENT) f |= TF_ACK;
        tcp_emit(s, s->flight_seq, f, s->flight_len ? s->tx : NULL, s->flight_len);
        s->last_tx = now;
    }
}

int net_connect(int id, const uint8_t ip[4], uint16_t port, uint32_t timeout_ms) {
    sock_t *s = sock_get(id);
    if (!s || s->type != NET_TCP || s->state != TCP_CLOSED || !port) return -1;
    if (!net_ready()) return -1;
    if (net_info()->firewall_out) return -1;
    if (!s->lport && net_bind(id, 0) < 0) return -1;
    s->rport = port;
    memcpy(s->rip, ip, 4);
    if (s->rip[0] == 127) memcpy(s->rip, net_info()->ip, 4);   /* loopback */
    s->iss = net_random();
    s->snd_una = s->snd_nxt = s->iss;
    s->rcv_nxt = 0;
    s->snd_wnd = 0;
    s->peer_closed = false;
    s->state = TCP_SYN_SENT;
    if (!tcp_send_new(s, TF_SYN, NULL, 0)) { sock_drop(s); return -1; }
    uint64_t end = arch_ticks_ms() + timeout_ms;
    net_connecting = true;
    while (s->used && s->state == TCP_SYN_SENT && arch_ticks_ms() < end) {
        net_poll();
        cpu_hlt();
    }
    net_connecting = false;
    if (!s->used || s->state != TCP_ESTABLISHED) {
        if (s->used) sock_drop(s);
        return -1;
    }
    return 0;
}

int net_accept(int id, uint8_t peer[4], uint16_t *peer_port, uint32_t timeout_ms) {
    sock_t *l = sock_get(id);
    if (!l || l->type != NET_TCP || l->state != TCP_LISTEN) return -1;
    uint64_t end = arch_ticks_ms() + timeout_ms;
    for (;;) {
        if (!l->used) return -1;
        if (l->accept_n > 0) {
            int child = l->accept_q[0];
            for (int i = 0; i + 1 < l->accept_n; i++) l->accept_q[i] = l->accept_q[i + 1];
            l->accept_n--;
            sock_t *c = sock_get(child);
            if (!c) continue;
            if (peer) memcpy(peer, c->rip, 4);
            if (peer_port) *peer_port = c->rport;
            return child;
        }
        if (arch_ticks_ms() >= end) return -1;
        net_poll();
        cpu_hlt();
    }
}

long net_send(int id, const void *buf, size_t len) {
    sock_t *s = sock_get(id);
    if (!s || s->type != NET_TCP) return -1;
    const uint8_t *p = buf;
    size_t sent = 0;
    while (sent < len) {
        if (!s->used) return -1;
        if (s->state != TCP_ESTABLISHED && s->state != TCP_CLOSE_WAIT) return -1;
        uint64_t end = arch_ticks_ms() + 8000;
        while (s->in_flight && s->used && arch_ticks_ms() < end) {
            net_poll();
            cpu_hlt();
        }
        if (!s->used || s->in_flight) return -1;
        size_t n = len - sent;
        if (n > s->mss) n = s->mss;
        if (n > TCP_WINDOW) n = TCP_WINDOW;
        memcpy(s->tx, p + sent, n);
        s->tx_len = (uint16_t)n;
        if (!tcp_send_new(s, TF_ACK, s->tx, n)) return -1;
        sent += n;
        end = arch_ticks_ms() + 8000;
        while (s->in_flight && s->used && arch_ticks_ms() < end) {
            net_poll();
            cpu_hlt();
        }
        if (!s->used || s->in_flight) return -1;
    }
    return (long)sent;
}

long net_recv(int id, void *buf, size_t len, uint32_t timeout_ms) {
    sock_t *s = sock_get(id);
    if (!s || !len) return -1;
    if (s->type == NET_UDP) {
        uint8_t src[4];
        uint16_t port;
        return net_recvfrom(id, buf, len, src, &port, timeout_ms);
    }
    uint64_t end = arch_ticks_ms() + timeout_ms;
    while (s->used && s->rx_len == 0 && !s->peer_closed &&
           s->state != TCP_CLOSED) {
        if (arch_ticks_ms() >= end) break;
        net_poll();
        cpu_hlt();
    }
    if (!s->used) return -1;
    if (s->rx_len) {
        size_t n = s->rx_len < len ? s->rx_len : len;
        memcpy(buf, s->rx, n);
        memmove(s->rx, s->rx + n, s->rx_len - n);
        s->rx_len = (uint16_t)(s->rx_len - n);
        if (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT)
            tcp_emit(s, s->snd_nxt, TF_ACK, NULL, 0);
        return (long)n;
    }
    return s->peer_closed ? 0 : -1;
}

int net_sendto(int id, const void *buf, size_t len, const uint8_t ip[4], uint16_t port) {
    uint8_t dst[4];
    memcpy(dst, ip, 4);
    if (dst[0] == 127) memcpy(dst, net_info()->ip, 4);
    ip = dst;
    sock_t *s = sock_get(id);
    if (!s || s->type != NET_UDP || !port) return -1;
    if (!net_ready()) return -1;
    if (net_info()->firewall_out && port != 67) return -1;   /* DHCP still works */
    if (!s->lport && net_bind(id, 0) < 0) return -1;
    if (len > UDP_PAYLOAD) return -1;
    udp_hdr_t *u = (udp_hdr_t *)udp_seg;
    u->sport = be16(s->lport);
    u->dport = be16(port);
    u->len = be16((uint16_t)(sizeof *u + len));
    u->csum = 0;
    memcpy(udp_seg + sizeof *u, buf, len);
    uint16_t c = net_l4_checksum(net_info()->ip, ip, NET_PROTO_UDP, udp_seg,
                                 sizeof *u + len);
    u->csum = be16(c ? c : 0xFFFFu);
    if (!net_ip_send(NET_PROTO_UDP, ip, udp_seg, sizeof *u + len)) return -1;
    memcpy(s->fw_peer, ip, 4);
    s->fw_port = port;
    s->fw_have = true;
    s->tx_bytes += (uint32_t)len;
    return (int)len;
}

long net_recvfrom(int id, void *buf, size_t len, uint8_t ip[4], uint16_t *port,
                  uint32_t timeout_ms) {
    sock_t *s = sock_get(id);
    if (!s) return -1;
    if (s->type == NET_TCP) {
        /* recvfrom() is a normal read on a stream socket; the peer address is
         * the connected address, like Linux reports for TCP. */
        if (ip) memcpy(ip, s->rip, 4);
        if (port) *port = s->rport;
        return net_recv(id, buf, len, timeout_ms);
    }
    if (s->type != NET_UDP) return -1;
    uint64_t end = arch_ticks_ms() + timeout_ms;
    while (s->used && s->qn == 0) {
        if (arch_ticks_ms() >= end) break;
        net_poll();
        cpu_hlt();
    }
    if (!s->used || s->qn == 0) return -1;
    size_t n = s->q[0].len < len ? s->q[0].len : len;
    memcpy(buf, s->q[0].data, n);
    if (ip) memcpy(ip, s->q[0].src, 4);
    if (port) *port = s->q[0].sport;
    for (int i = 0; i + 1 < s->qn; i++) s->q[i] = s->q[i + 1];
    s->qn--;
    return (long)n;
}

void net_udp_input(const uint8_t src[4], const void *packet, size_t len) {
    if (len < sizeof(udp_hdr_t)) return;
    const udp_hdr_t *u = (const udp_hdr_t *)packet;
    uint16_t dport = be16(u->dport);
    uint16_t ulen = be16(u->len);
    if (ulen < sizeof *u || ulen > len) return;
    if (u->csum && net_l4_checksum(src, net_info()->ip, NET_PROTO_UDP, packet, ulen) != 0) {
        return;
    }
    sock_t *best = NULL;
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        sock_t *s = &socks[i];
        if (!s->used || s->type != NET_UDP || s->lport != dport) continue;
        if (s->rip[0] || s->rip[1] || s->rip[2] || s->rip[3]) {
            if (memcmp(s->rip, src, 4)) continue;
        }
        best = s;
        break;
    }
    if (!best) return;
    if (net_info()->firewall_in) {
        uint16_t sport = be16(u->sport);
        bool expected = best->fw_have && best->fw_port == sport &&
                        !memcmp(best->fw_peer, src, 4);
        if (!expected && best->lport != 68) return;   /* keep DHCP replies */
    }
    if (best->qn >= UDP_QUEUE) {
        return;
    }
    size_t n = ulen - sizeof *u;
    if (n > UDP_PAYLOAD) return;
    best->q[best->qn].len = (uint16_t)n;
    best->q[best->qn].sport = be16(u->sport);
    memcpy(best->q[best->qn].src, src, 4);
    memcpy(best->q[best->qn].data, (const uint8_t *)packet + sizeof *u, n);
    best->qn++;
    best->rx_bytes += (uint32_t)n;
}

int net_sockets_snapshot(net_sock_row_t *rows, int max) {
    int n = 0;
    for (int i = 0; i < NET_MAX_SOCKETS && n < max; i++) {
        sock_t *s = &socks[i];
        if (!s->used) continue;
        rows[n].id = i;
        rows[n].type = s->type;
        rows[n].state = s->state;
        rows[n].lport = s->lport;
        rows[n].rport = s->rport;
        memcpy(rows[n].peer, s->rip, 4);
        rows[n].rx_bytes = s->rx_bytes;
        rows[n].tx_bytes = s->tx_bytes;
        n++;
    }
    return n;
}

/* ---------------------------------------------------------------------- DHCP */

#define DHCP_MAGIC 0x63825363u

static int      dhcp_fd = -1;
static uint8_t  dhcp_phase;          /* 0 off, 1 discover, 2 request, 3 bound */
static uint64_t dhcp_bound;          /* ms at the last ACK */
static uint32_t dhcp_xid;
static uint64_t dhcp_next;
static int      dhcp_retries;
static uint8_t  dhcp_req[4], dhcp_srv[4];
static uint8_t  dhcp_offer_mask[4], dhcp_offer_gw[4], dhcp_offer_dns[4];

void net_dhcp_stop(void) {
    if (dhcp_fd >= 0) net_close(dhcp_fd);
    dhcp_fd = -1;
    dhcp_phase = 0;
}

bool net_dhcp_bound(void) { return dhcp_phase == 3; }

static void dhcp_build(uint8_t type, const uint8_t requested[4], uint8_t *pkt, size_t *len) {
    memset(pkt, 0, 300);
    pkt[0] = 1;                     /* BOOTREQUEST */
    pkt[1] = 1;                     /* ethernet */
    pkt[2] = 6;                     /* hardware address length */
    *(uint32_t *)(pkt + 4) = be32(dhcp_xid);
    pkt[10] = 0x80;                 /* broadcast flag */
    memcpy(pkt + 28, net_info()->mac, 6);
    *(uint32_t *)(pkt + 236) = be32(DHCP_MAGIC);
    size_t o = 240;
    pkt[o++] = 53; pkt[o++] = 1; pkt[o++] = type;
    if (requested) {
        pkt[o++] = 50; pkt[o++] = 4; memcpy(pkt + o, requested, 4); o += 4;
        pkt[o++] = 54; pkt[o++] = 4; memcpy(pkt + o, dhcp_srv, 4); o += 4;
    }
    pkt[o++] = 55; pkt[o++] = 3; pkt[o++] = 1; pkt[o++] = 3; pkt[o++] = 6;
    pkt[o++] = 255;
    *len = o;
}

static void dhcp_send(uint8_t type, const uint8_t requested[4]) {
    if (dhcp_fd < 0) return;
    static uint8_t pkt[300];
    size_t len = 0;
    dhcp_build(type, requested, pkt, &len);
    static const uint8_t bcast[4] = { 255, 255, 255, 255 };
    net_sendto(dhcp_fd, pkt, len, bcast, 67);
}

static void dhcp_option(const uint8_t *pkt, size_t len, uint8_t code, uint8_t *out,
                        size_t out_cap, size_t *out_len) {
    size_t o = 240;
    *out_len = 0;
    while (o < len) {
        uint8_t c = pkt[o++];
        if (c == 0) continue;
        if (c == 255) break;
        if (o >= len) break;
        uint8_t n = pkt[o++];
        if (o + n > len) break;
        if (c == code && n <= out_cap) {
            memcpy(out, pkt + o, n);
            *out_len = n;
            return;
        }
        o += n;
    }
}

static void dhcp_handle(const uint8_t *pkt, size_t len) {
    if (len < 240 || pkt[0] != 2) return;
    if (be32(*(const uint32_t *)(pkt + 4)) != dhcp_xid) return;
    if (be32(*(const uint32_t *)(pkt + 236)) != DHCP_MAGIC) return;
    uint8_t type = 0;
    size_t n = 0;
    dhcp_option(pkt, len, 53, &type, 1, &n);
    if (!type) return;

    if (type == 2 && dhcp_phase == 1) {              /* offer */
        memcpy(dhcp_req, pkt + 16, 4);
        dhcp_option(pkt, len, 1, dhcp_offer_mask, 4, &n);
        dhcp_option(pkt, len, 3, dhcp_offer_gw, 4, &n);
        dhcp_option(pkt, len, 6, dhcp_offer_dns, 4, &n);
        dhcp_option(pkt, len, 54, dhcp_srv, 4, &n);
        dhcp_phase = 2;
        dhcp_retries = 0;
        dhcp_next = arch_ticks_ms() + 1000;
        dhcp_send(3, dhcp_req);                      /* request */
        strncpy(net_info_mut()->dhcp_state, "requesting",
                sizeof net_info_mut()->dhcp_state - 1);
    } else if (type == 5 && dhcp_phase == 2) {       /* ack */
        net_info_t *ni = net_info_mut();
        memcpy(ni->ip, pkt + 16, 4);
        dhcp_option(pkt, len, 1, ni->mask, 4, &n);
        if (n != 4) memset(ni->mask, 0, 4);
        dhcp_option(pkt, len, 3, ni->gw, 4, &n);
        if (n != 4) memcpy(ni->gw, dhcp_offer_gw, 4);
        dhcp_option(pkt, len, 6, ni->dns, 4, &n);
        if (n != 4) memcpy(ni->dns, dhcp_offer_dns, 4);
        uint8_t lease[4] = { 0, 0, 0, 0 };
        dhcp_option(pkt, len, 51, lease, 4, &n);
        ni->lease_s = ((uint32_t)lease[0] << 24) | ((uint32_t)lease[1] << 16) |
                      ((uint32_t)lease[2] << 8) | lease[3];
        ni->dhcp = true;
        dhcp_phase = 3;
        dhcp_bound = arch_ticks_ms();
        strncpy(ni->dhcp_state, "bound", sizeof ni->dhcp_state - 1);
        if (dhcp_fd >= 0) { net_close(dhcp_fd); dhcp_fd = -1; }
    } else if (type == 6) {                          /* nak */
        dhcp_phase = 0;
        strncpy(net_info_mut()->dhcp_state, "denied",
                sizeof net_info_mut()->dhcp_state - 1);
        if (dhcp_fd >= 0) { net_close(dhcp_fd); dhcp_fd = -1; }
    }
}

void net_dhcp_start(void) {
    if (!net_ready()) return;
    net_dhcp_stop();
    dhcp_fd = net_socket(NET_UDP);
    if (dhcp_fd < 0) return;
    if (net_bind(dhcp_fd, 68) < 0) { net_close(dhcp_fd); dhcp_fd = -1; return; }
    dhcp_xid = net_random();
    dhcp_phase = 1;
    dhcp_retries = 0;
    dhcp_next = arch_ticks_ms();
    memset(net_info_mut()->ip, 0, 4);
    memset(net_info_mut()->mask, 0, 4);
    memset(net_info_mut()->gw, 0, 4);
    memset(net_info_mut()->dns, 0, 4);
    strncpy(net_info_mut()->dhcp_state, "discovering",
            sizeof net_info_mut()->dhcp_state - 1);
    dhcp_send(1, NULL);
}

bool net_dhcp_renew(uint32_t timeout_ms) {
    net_dhcp_start();
    uint64_t end = arch_ticks_ms() + timeout_ms;
    while (arch_ticks_ms() < end && dhcp_phase && dhcp_phase != 3) {
        net_poll();
        cpu_hlt();
    }
    return dhcp_phase == 3;
}

static void dhcp_poll(void) {
    if (dhcp_fd >= 0) {
        static uint8_t pkt[600];
        uint8_t src[4];
        uint16_t port;
        for (int guard = 0; guard < 4; guard++) {
            long n = net_recvfrom(dhcp_fd, pkt, sizeof pkt, src, &port, 0);
            if (n <= 0) break;
            dhcp_handle(pkt, (size_t)n);
        }
    }
    if ((dhcp_phase == 1 || dhcp_phase == 2) && arch_ticks_ms() >= dhcp_next) {
        if (++dhcp_retries > 4) {
            dhcp_phase = 0;
            strncpy(net_info_mut()->dhcp_state, "no server",
                    sizeof net_info_mut()->dhcp_state - 1);
            if (dhcp_fd >= 0) { net_close(dhcp_fd); dhcp_fd = -1; }
        } else {
            dhcp_send(dhcp_phase == 1 ? 1 : 3, dhcp_phase == 2 ? dhcp_req : NULL);
            dhcp_next = arch_ticks_ms() + 2000;
        }
    }
    /* Renew at half the lease: a fresh discover/request refreshes the lease
     * and moves to a new server if the old one has gone away. */
    const net_info_t *ni = net_info();
    if (dhcp_phase == 3 && ni->lease_s &&
        arch_ticks_ms() - dhcp_bound >= (uint64_t)ni->lease_s * 500) {
        net_dhcp_start();
    }
}

/* ----------------------------------------------------------------------- DNS */

static int dns_encode(const char *name, uint8_t *out, size_t cap) {
    if (!name || !*name) return -1;   /* the root name is not a lookup target */
    size_t o = 0;
    const char *p = name;
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t n = dot ? (size_t)(dot - p) : strlen(p);
        if (!n || n > 63 || o + n + 1 >= cap) return -1;
        out[o++] = (uint8_t)n;
        memcpy(out + o, p, n);
        o += n;
        if (!dot) break;
        p = dot + 1;
    }
    if (o + 1 > cap) return -1;
    out[o++] = 0;
    return (int)o;
}

static size_t dns_skip_name(const uint8_t *buf, size_t len, size_t off) {
    int guard = 0;
    while (off < len && guard++ < 128) {
        uint8_t c = buf[off];
        if (!c) return off + 1;
        if ((c & 0xC0) == 0xC0) return off + 2;
        off += (size_t)c + 1;
    }
    return off;
}

int net_resolve(const char *name, uint8_t out[4], uint32_t timeout_ms) {
    if (net_parse_ip(name, out)) return 0;
    if (!strcmp(name, "localhost")) {
        static const uint8_t lo[4] = { 127, 0, 0, 1 };
        memcpy(out, lo, 4);
        return 0;
    }
    if (!net_ready()) return -1;
    const net_info_t *ni = net_info();
    uint8_t zero[4] = { 0, 0, 0, 0 };
    if (!memcmp(ni->dns, zero, 4)) return -1;
    size_t nlen = strlen(name);
    if (nlen < 1 || nlen > 253) return -1;

    int fd = net_socket(NET_UDP);
    if (fd < 0) return -1;
    if (net_bind(fd, 0) < 0) { net_close(fd); return -1; }

    static uint8_t query[300], reply[600];
    memset(query, 0, sizeof query);
    uint16_t id = (uint16_t)net_random();
    query[0] = (uint8_t)(id >> 8);
    query[1] = (uint8_t)id;
    query[2] = 1;                       /* recursion desired */
    query[5] = 1;                       /* qdcount */
    int qn = dns_encode(name, query + 12, sizeof query - 12);
    size_t qo = 12 + (size_t)qn;
    query[qo++] = 0;
    query[qo++] = 1;                    /* type A */
    query[qo++] = 0;
    query[qo++] = 1;                    /* class IN */
    net_sendto(fd, query, qo, ni->dns, 53);

    int found = -1;
    uint64_t end = arch_ticks_ms() + timeout_ms;
    while (arch_ticks_ms() < end && found < 0) {
        uint8_t src[4];
        uint16_t sport;
        long n = net_recvfrom(fd, reply, sizeof reply, src, &sport, 200);
        if (n <= 0) continue;
        if ((size_t)n < 12) continue;
        uint16_t rid = (uint16_t)((reply[0] << 8) | reply[1]);
        if (rid != id || !(reply[2] & 0x80)) continue;
        uint16_t qd = (uint16_t)((reply[4] << 8) | reply[5]);
        uint16_t an = (uint16_t)((reply[6] << 8) | reply[7]);
        size_t off = 12;
        for (uint16_t i = 0; i < qd && off < (size_t)n; i++) {
            off = dns_skip_name(reply, (size_t)n, off) + 4;
        }
        for (uint16_t i = 0; i < an && off + 10 <= (size_t)n; i++) {
            off = dns_skip_name(reply, (size_t)n, off);
            if (off + 10 > (size_t)n) break;
            uint16_t type = (uint16_t)((reply[off] << 8) | reply[off + 1]);
            uint16_t cls = (uint16_t)((reply[off + 2] << 8) | reply[off + 3]);
            uint16_t rdlen = (uint16_t)((reply[off + 8] << 8) | reply[off + 9]);
            off += 10;
            if (off + rdlen > (size_t)n) break;
            if (type == 1 && cls == 1 && rdlen == 4) {
                memcpy(out, reply + off, 4);
                found = 0;
                break;
            }
            off += rdlen;
        }
    }
    net_close(fd);
    return found;
}

/* -------------------------------------------------------------------- polling */

void net_sock_poll(void) {
    dhcp_poll();
    tcp_timer();
}

/* ------------------------------------------------------------------- selftest */

int net_sock_selftest(stream_t *out) {
    int fails = 0;
    uint8_t encoded[16];
    int n = dns_encode("a.bc", encoded, sizeof encoded);
    static const uint8_t want[] = { 1, 'a', 2, 'b', 'c', 0 };
    if (n != (int)sizeof want || memcmp(encoded, want, sizeof want)) {
        stream_printf(out, "  network: dns name encoding\n");
        fails++;
    }
    if (dns_encode("", encoded, sizeof encoded) != -1) {
        stream_printf(out, "  network: dns accepted an empty name\n");
        fails++;
    }
    /* Without a NIC the table must refuse sockets, not hand out invalid ids. */
    if (!net_ready()) {
        if (net_socket(NET_TCP) != -1 || net_socket(NET_UDP) != -1) {
            stream_printf(out, "  network: socket allocation without an adapter\n");
            fails++;
        }
        net_sock_row_t rows[NET_MAX_SOCKETS];
        if (net_sockets_snapshot(rows, NET_MAX_SOCKETS) != 0) {
            stream_printf(out, "  network: socket snapshot without an adapter\n");
            fails++;
        }
    }
    return fails;
}
