/* Spiral - packet firewall
 *
 * A small first-match rule table in front of the IPv4 and IPv6 stacks.  Each
 * direction has a default policy and up to FW_MAX_RULES rules; a rule can
 * match the protocol, the destination port range and, for IPv4, source and
 * destination prefixes.  IPv6 rules match protocol and port (address
 * prefixes are an IPv4-only field), which is recorded as a gap rather than
 * silently ignored.
 */
#ifndef SPIRAL_FIREWALL_H
#define SPIRAL_FIREWALL_H

#include "kernel.h"
#include "fs.h"

#define FW_MAX_RULES 16

typedef enum { FW_DIR_IN = 0, FW_DIR_OUT = 1 } fw_dir_t;

typedef struct {
    bool     used;
    bool     allow;
    uint8_t  dir;
    uint8_t  proto;          /* 0 any, 1 icmp, 6 tcp, 17 udp, 58 icmp6 */
    uint16_t port_lo, port_hi;
    uint8_t  src[4], src_mask[4];
    uint8_t  dst[4], dst_mask[4];
    uint64_t hits;
} fw_rule_t;

/* Checks used by the stack; a drop increments the per-rule and global
 * counters.  Addresses are in network byte order. */
bool fw_check4(fw_dir_t dir, uint8_t proto, const uint8_t src[4],
               const uint8_t dst[4], uint16_t sport, uint16_t dport);
bool fw_check6(fw_dir_t dir, uint8_t proto, uint16_t sport, uint16_t dport);

void fw_set_default(fw_dir_t dir, bool allow);
bool fw_default(fw_dir_t dir);
void fw_set_icmp_block(bool block);
bool fw_icmp_blocked(void);

/* Adds a rule; port_lo/hi 0/0xffff mean any port, zero masks mean any
 * address.  Returns the rule index or -1 when the table is full. */
int  fw_add(fw_dir_t dir, bool allow, uint8_t proto,
            uint16_t port_lo, uint16_t port_hi,
            const uint8_t src[4], const uint8_t src_mask[4],
            const uint8_t dst[4], const uint8_t dst_mask[4]);
bool fw_del(int index);
void fw_flush(void);
int  fw_rule_count(void);
uint64_t fw_dropped(void);

void fw_status(stream_t *out);
bool fw_selftest(void);

#endif /* SPIRAL_FIREWALL_H */
