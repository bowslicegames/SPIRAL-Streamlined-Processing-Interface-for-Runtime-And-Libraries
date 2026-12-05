/* Spiral - packet firewall implementation */
#include "firewall.h"
#include "net.h"
#include "net_internal.h"
#include "net6.h"
#include "spinlock.h"

static fw_rule_t rules[FW_MAX_RULES];
static bool default_allow[2] = { true, true };
static bool icmp_block;
static uint64_t dropped;
/* Guards the rule table and its counters: APs can run network jobs now. */
static spinlock_t fw_lock;

/* A tiny reverse-flow table.  A stateless inbound default of drop would
 * otherwise discard the replies to our own DNS, HTTP, TCP and DHCP traffic;
 * an allowed outbound packet records the tuple and a matching inbound packet
 * is admitted when no explicit inbound rule matched. */
#define FW_FLOWS 32
#define FW_FLOW_TTL_MS 120000
typedef struct {
    bool     used;
    uint8_t  proto;
    uint16_t lport, rport;
    uint8_t  rip[4];
    uint64_t seen;
} fw_flow_t;
static fw_flow_t flows[FW_FLOWS];

static void flow_record_locked(uint8_t proto, uint16_t lport, uint16_t rport,
                               const uint8_t rip[4]) {
    if (proto != 6 && proto != 17) return;
    uint64_t now = arch_ticks_ms();
    int free_i = -1, oldest = -1;
    for (int i = 0; i < FW_FLOWS; i++) {
        if (flows[i].used && now - flows[i].seen > FW_FLOW_TTL_MS)
            flows[i].used = false;
        if (!flows[i].used) { if (free_i < 0) free_i = i; }
        else if (oldest < 0 || flows[i].seen < flows[oldest].seen) oldest = i;
    }
    int i = free_i >= 0 ? free_i : oldest;
    if (i < 0) return;
    flows[i].used = true;
    flows[i].proto = proto;
    flows[i].lport = lport;
    flows[i].rport = rport;
    flows[i].seen = now;
    if (rip) memcpy(flows[i].rip, rip, 4);
    else memset(flows[i].rip, 0, 4);
}

static bool flow_match_locked(uint8_t proto, uint16_t lport, uint16_t rport,
                              const uint8_t rip[4]) {
    if (proto != 6 && proto != 17) return false;
    uint64_t now = arch_ticks_ms();
    for (int i = 0; i < FW_FLOWS; i++) {
        fw_flow_t *f = &flows[i];
        if (!f->used || now - f->seen > FW_FLOW_TTL_MS) continue;
        if (f->proto != proto || f->lport != lport || f->rport != rport)
            continue;
        bool wildcard = !rip || f->rip[0] + f->rip[1] + f->rip[2] +
                                 f->rip[3] == 0;
        bool broadcast = f->rip[0] == 255 && f->rip[1] == 255 &&
                         f->rip[2] == 255 && f->rip[3] == 255;
        if (rip && !wildcard && !broadcast && memcmp(f->rip, rip, 4))
            continue;
        f->seen = now;
        return true;
    }
    return false;
}

static bool prefix_match(const uint8_t addr[4], const uint8_t net[4],
                         const uint8_t mask[4]) {
    for (int i = 0; i < 4; i++)
        if ((addr[i] ^ net[i]) & mask[i]) return false;
    return true;
}

static bool mask_any(const uint8_t mask[4]) {
    return !(mask[0] | mask[1] | mask[2] | mask[3]);
}

static bool port_match(const fw_rule_t *r, uint16_t dport) {
    if (r->port_lo == 0 && r->port_hi == 0xFFFF) return true;
    return dport >= r->port_lo && dport <= r->port_hi;
}

static const fw_rule_t *match4(fw_dir_t dir, uint8_t proto,
                               const uint8_t src[4], const uint8_t dst[4],
                               uint16_t dport) {
    for (int i = 0; i < FW_MAX_RULES; i++) {
        const fw_rule_t *r = &rules[i];
        if (!r->used || r->dir != (uint8_t)dir) continue;
        if (r->proto && r->proto != proto) continue;
        if (!port_match(r, dport)) continue;
        if (!mask_any(r->src_mask) && !prefix_match(src, r->src, r->src_mask))
            continue;
        if (!mask_any(r->dst_mask) && !prefix_match(dst, r->dst, r->dst_mask))
            continue;
        return r;
    }
    return NULL;
}

static bool match6(fw_dir_t dir, uint8_t proto, uint16_t dport,
                   const fw_rule_t **out) {
    for (int i = 0; i < FW_MAX_RULES; i++) {
        const fw_rule_t *r = &rules[i];
        if (!r->used || r->dir != (uint8_t)dir) continue;
        /* Address prefixes are IPv4; do not let such a rule match IPv6. */
        if (!mask_any(r->src_mask) || !mask_any(r->dst_mask)) continue;
        if (r->proto && r->proto != proto) continue;
        if (!port_match(r, dport)) continue;
        *out = r;
        return true;
    }
    return false;
}

bool fw_check4(fw_dir_t dir, uint8_t proto, const uint8_t src[4],
               const uint8_t dst[4], uint16_t sport, uint16_t dport) {
    spin_lock(&fw_lock);
    fw_rule_t *r = (fw_rule_t *)match4(dir, proto, src, dst, dport);
    bool allow;
    if (r) {
        r->hits++;
        if (!r->allow) dropped++;
        allow = r->allow;
    } else if (proto == 1 || proto == 58) {
        /* Echo policy is enforced where the type is known (the IPv4/IPv6
         * ICMP handlers); ND/RA must survive an inbound default drop. */
        allow = true;
    } else if (dir == FW_DIR_IN && !default_allow[dir] &&
               flow_match_locked(proto, dport, sport, src)) {
        allow = true;                  /* reply to an allowed outbound flow */
    } else {
        if (!default_allow[dir]) dropped++;
        allow = default_allow[dir];
    }
    if (allow && dir == FW_DIR_OUT)
        flow_record_locked(proto, sport, dport, dst);
    spin_unlock(&fw_lock);
    return allow;
}

bool fw_check6(fw_dir_t dir, uint8_t proto, uint16_t sport, uint16_t dport) {
    spin_lock(&fw_lock);
    const fw_rule_t *r = NULL;
    bool allow;
    if (match6(dir, proto, dport, &r)) {
        ((fw_rule_t *)r)->hits++;
        if (!r->allow) dropped++;
        allow = r->allow;
    } else if (proto == 58) {
        allow = true;                  /* echo policy is in net6; ND passes */
    } else if (dir == FW_DIR_IN && !default_allow[dir] &&
               flow_match_locked(proto, dport, sport, NULL)) {
        allow = true;
    } else {
        if (!default_allow[dir]) dropped++;
        allow = default_allow[dir];
    }
    if (allow && dir == FW_DIR_OUT)
        flow_record_locked(proto, sport, dport, NULL);
    spin_unlock(&fw_lock);
    return allow;
}

void fw_set_default(fw_dir_t dir, bool allow) {
    spin_lock(&fw_lock);
    if (dir <= FW_DIR_OUT) default_allow[dir] = allow;
    spin_unlock(&fw_lock);
}

bool fw_default(fw_dir_t dir) {
    return dir <= FW_DIR_OUT ? default_allow[dir] : true;
}

void fw_set_icmp_block(bool block) {
    spin_lock(&fw_lock);
    icmp_block = block;
    spin_unlock(&fw_lock);
}
bool fw_icmp_blocked(void) { return icmp_block; }

int fw_add(fw_dir_t dir, bool allow, uint8_t proto,
           uint16_t port_lo, uint16_t port_hi,
           const uint8_t src[4], const uint8_t src_mask[4],
           const uint8_t dst[4], const uint8_t dst_mask[4]) {
    spin_lock(&fw_lock);
    int slot = 0;
    while (slot < FW_MAX_RULES && rules[slot].used) slot++;
    if (slot == FW_MAX_RULES) { spin_unlock(&fw_lock); return -1; }
    {
        fw_rule_t *r = &rules[slot];
        memset(r, 0, sizeof *r);
        r->used = true;
        r->allow = allow;
        r->dir = (uint8_t)dir;
        r->proto = proto;
        r->port_lo = port_lo;
        r->port_hi = port_hi;
        if (src) memcpy(r->src, src, 4);
        if (src_mask) memcpy(r->src_mask, src_mask, 4);
        if (dst) memcpy(r->dst, dst, 4);
        if (dst_mask) memcpy(r->dst_mask, dst_mask, 4);
    }
    spin_unlock(&fw_lock);
    return slot;
}

bool fw_del(int index) {
    spin_lock(&fw_lock);
    if (index < 0 || index >= FW_MAX_RULES || !rules[index].used) {
        spin_unlock(&fw_lock);
        return false;
    }
    /* Keep the table dense so add always appends and indices stay ordered. */
    for (int i = index; i + 1 < FW_MAX_RULES; i++) rules[i] = rules[i + 1];
    memset(&rules[FW_MAX_RULES - 1], 0, sizeof rules[0]);
    spin_unlock(&fw_lock);
    return true;
}

void fw_flush(void) {
    spin_lock(&fw_lock);
    memset(rules, 0, sizeof rules);
    memset(flows, 0, sizeof flows);
    dropped = 0;
    spin_unlock(&fw_lock);
}

int fw_rule_count(void) {
    int n = 0;
    spin_lock(&fw_lock);
    for (int i = 0; i < FW_MAX_RULES; i++) if (rules[i].used) n++;
    spin_unlock(&fw_lock);
    return n;
}

uint64_t fw_dropped(void) {
    return __atomic_load_n(&dropped, __ATOMIC_RELAXED);
}

static const char *proto_name(uint8_t p) {
    switch (p) {
    case 0:  return "any";
    case 1:  return "icmp";
    case 6:  return "tcp";
    case 17: return "udp";
    case 58: return "icmp6";
    default: return "?";
    }
}

void fw_status(stream_t *out) {
    fw_rule_t snap[FW_MAX_RULES];
    bool in_allow, out_allow, icmp;
    uint64_t drops;
    int count = 0;
    spin_lock(&fw_lock);
    memcpy(snap, rules, sizeof snap);
    in_allow = default_allow[FW_DIR_IN];
    out_allow = default_allow[FW_DIR_OUT];
    icmp = icmp_block;
    drops = dropped;
    for (int i = 0; i < FW_MAX_RULES; i++) if (snap[i].used) count++;
    spin_unlock(&fw_lock);
    stream_printf(out, "firewall: default in %s, out %s, icmp echo %s, "
                       "%d rules, %llu dropped\n",
                  in_allow ? "allow" : "drop", out_allow ? "allow" : "drop",
                  icmp ? "blocked" : "allowed", count,
                  (unsigned long long)drops);
    for (int i = 0; i < FW_MAX_RULES; i++) {
        const fw_rule_t *r = &snap[i];
        if (!r->used) continue;
        stream_printf(out, "  %2d %-3s %-5s %-5s ", i,
                      r->dir == FW_DIR_IN ? "in" : "out",
                      r->allow ? "allow" : "drop", proto_name(r->proto));
        if (r->port_lo == 0 && r->port_hi == 0xFFFF)
            stream_printf(out, "port any ");
        else
            stream_printf(out, "port %u-%u ", r->port_lo, r->port_hi);
        if (!mask_any(r->src_mask) || !mask_any(r->dst_mask)) {
            stream_printf(out, "src %u.%u.%u.%u/%u.%u.%u.%u ",
                          r->src[0], r->src[1], r->src[2], r->src[3],
                          r->src_mask[0], r->src_mask[1],
                          r->src_mask[2], r->src_mask[3]);
            stream_printf(out, "dst %u.%u.%u.%u/%u.%u.%u.%u ",
                          r->dst[0], r->dst[1], r->dst[2], r->dst[3],
                          r->dst_mask[0], r->dst_mask[1],
                          r->dst_mask[2], r->dst_mask[3]);
        } else {
            stream_printf(out, "addr any ");
        }
        stream_printf(out, "hits %llu\n", (unsigned long long)r->hits);
    }
}

bool fw_selftest(void) {
    bool ok = true;
    int fail_line = 0;
#define FWREQ(c) do { if (!(c)) { if (!fail_line) fail_line = __LINE__; \
                                 ok = false; } } while (0)
    static const uint8_t a[4] = { 10, 0, 0, 1 };
    static const uint8_t b[4] = { 10, 0, 0, 2 };
    static const uint8_t net10[4] = { 10, 0, 0, 0 };
    static const uint8_t mask24[4] = { 255, 255, 255, 0 };
    fw_flush();
    fw_set_default(FW_DIR_IN, true);
    fw_set_default(FW_DIR_OUT, true);
    uint64_t before = fw_dropped();

    int r = fw_add(FW_DIR_OUT, false, 6, 80, 80, NULL, NULL, NULL, NULL);
    FWREQ(r >= 0);
    FWREQ(!fw_check4(FW_DIR_OUT, 6, a, b, 1234, 80));
    FWREQ(fw_check4(FW_DIR_OUT, 6, a, b, 1234, 81));
    FWREQ(fw_check4(FW_DIR_OUT, 17, a, b, 1, 80));
    FWREQ(fw_dropped() == before + 1);

    /* First match wins. */
    fw_flush();
    fw_add(FW_DIR_IN, true, 17, 53, 53, NULL, NULL, NULL, NULL);
    fw_add(FW_DIR_IN, false, 0, 0, 0xFFFF, NULL, NULL, NULL, NULL);
    FWREQ(fw_check4(FW_DIR_IN, 17, a, b, 5000, 53));
    FWREQ(!fw_check4(FW_DIR_IN, 6, a, b, 5000, 22));

    /* Prefix matching. */
    fw_flush();
    fw_add(FW_DIR_OUT, false, 0, 0, 0xFFFF, net10, mask24, NULL, NULL);
    static const uint8_t other[4] = { 10, 0, 1, 1 };
    FWREQ(!fw_check4(FW_DIR_OUT, 6, a, b, 1, 443));
    FWREQ(fw_check4(FW_DIR_OUT, 6, other, b, 1, 443));

    /* IPv6 rules ignore IPv4 prefixes. */
    fw_flush();
    fw_add(FW_DIR_OUT, false, 17, 53, 53, NULL, NULL, NULL, NULL);
    FWREQ(!fw_check6(FW_DIR_OUT, 17, 1234, 53));
    FWREQ(fw_check6(FW_DIR_OUT, 6, 1234, 53));
    FWREQ(fw_check6(FW_DIR_OUT, 17, 1234, 54));

    /* Default policy: TCP/UDP obey it, ICMP/ND are exempt so echo policy
     * and neighbour discovery are not decided by the direction default. */
    fw_flush();
    fw_set_default(FW_DIR_IN, false);
    FWREQ(!fw_check6(FW_DIR_IN, 17, 1, 2));
    FWREQ(fw_check6(FW_DIR_IN, 58, 0, 0));
    fw_set_default(FW_DIR_IN, true);
    FWREQ(fw_check6(FW_DIR_IN, 58, 0, 0));

    /* The ICMP switch and the direction defaults are independent. */
    fw_set_default(FW_DIR_IN, false);
    fw_set_icmp_block(true);
    FWREQ(!fw_default(FW_DIR_IN));
    fw_set_icmp_block(false);
    FWREQ(!fw_default(FW_DIR_IN));
    fw_set_default(FW_DIR_IN, true);

    /* Return traffic for an allowed outbound flow survives inbound drop. */
    fw_flush();
    fw_set_default(FW_DIR_IN, false);
    fw_set_default(FW_DIR_OUT, true);
    static const uint8_t peer[4] = { 10, 0, 0, 9 };
    FWREQ(fw_check4(FW_DIR_OUT, 6, a, peer, 40000, 80));
    FWREQ(fw_check4(FW_DIR_IN, 6, peer, a, 80, 40000));
    FWREQ(!fw_check4(FW_DIR_IN, 6, peer, a, 80, 40001));
    /* An explicit inbound rule still overrides the flow exception. */
    fw_add(FW_DIR_IN, false, 6, 40000, 40000, NULL, NULL, NULL, NULL);
    FWREQ(!fw_check4(FW_DIR_IN, 6, peer, a, 80, 40000));
    /* A broadcast outbound flow (DHCP) matches the server's unicast reply. */
    fw_flush();
    fw_set_default(FW_DIR_IN, false);
    static const uint8_t bcast[4] = { 255, 255, 255, 255 };
    static const uint8_t server[4] = { 10, 0, 0, 1 };
    FWREQ(fw_check4(FW_DIR_OUT, 17, a, bcast, 68, 67));
    FWREQ(fw_check4(FW_DIR_IN, 17, server, a, 67, 68));
    /* The same exception applies to IPv6, keyed by protocol and ports. */
    fw_flush();
    fw_set_default(FW_DIR_IN, false);
    FWREQ(fw_check6(FW_DIR_OUT, 17, 5000, 53));
    FWREQ(fw_check6(FW_DIR_IN, 17, 53, 5000));
    FWREQ(!fw_check6(FW_DIR_IN, 17, 53, 5001));
    fw_set_default(FW_DIR_IN, true);

    /* Deleting keeps the table dense, so adding appends in display order. */
    fw_flush();
    int a0 = fw_add(FW_DIR_OUT, true, 6, 80, 80, NULL, NULL, NULL, NULL);
    int a1 = fw_add(FW_DIR_OUT, false, 17, 53, 53, NULL, NULL, NULL, NULL);
    FWREQ(a0 == 0 && a1 == 1);
    FWREQ(fw_del(a0));
    int a2 = fw_add(FW_DIR_OUT, true, 6, 443, 443, NULL, NULL, NULL, NULL);
    FWREQ(a2 == 1);

    /* End to end through the IPv6 loopback send path. */
    fw_flush();
    net6_init();
    int s6 = net6_socket();
    net6_addr_t lo;
    FWREQ(s6 >= 0 && net6_parse("::1", &lo));
    if (s6 >= 0) {
        net6_bind(s6, 47002);
        fw_add(FW_DIR_OUT, false, 17, 47002, 47002, NULL, NULL, NULL, NULL);
        bool dropped = net6_sendto(s6, "x", 1, &lo, 47002) < 0;
        fw_del(0);
        bool sent = net6_sendto(s6, "x", 1, &lo, 47002) == 1;
        char got[4] = { 0 };
        long n = net6_recvfrom(s6, got, sizeof got, NULL, NULL, 200);
        net6_close(s6);
        FWREQ(dropped);
        FWREQ(sent);
        FWREQ(n == 1 && got[0] == 'x');
    }

    fw_flush();
    fw_set_default(FW_DIR_IN, true);
    fw_set_default(FW_DIR_OUT, true);
    if (!ok) kprintf("[fw] selftest failed at line %d\n", fail_line);
#undef FWREQ
    return ok;
}
