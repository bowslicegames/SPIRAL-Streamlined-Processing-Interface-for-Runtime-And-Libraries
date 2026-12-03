/* Spiral - IPv6 foundation
 *
 * IPv6 lives beside the IPv4 stack rather than replacing it: link-local
 * address generation, neighbour discovery, ICMPv6 echo, router solicitation,
 * router advertisement processing/SLAAC and UDP6 sockets over the same
 * Ethernet driver.  Loopback
 * (::1) is always available; the self-test also drives an external L2 peer,
 * SLAAC and a router, none of which claims a real upstream IPv6 network.
 */
#ifndef SPIRAL_NET6_H
#define SPIRAL_NET6_H

#include "kernel.h"
#include "fs.h"

#define NET6_MAX_SOCKETS 8
#define NET6_PAYLOAD     1200

typedef struct {
    uint8_t b[16];
} net6_addr_t;

typedef struct {
    bool     ready;
    bool     link_ready;
    bool     global_ready;
    bool     router_ready;
    net6_addr_t linklocal;
    net6_addr_t loopback;
    net6_addr_t global;
    net6_addr_t router;
    uint8_t  global_prefix;
    uint8_t  router_mac[6];
    uint64_t rx_packets, tx_packets, rx_bytes, tx_bytes;
    uint32_t ns_sent, na_sent, nd_hits, nd_misses;
    uint32_t rs_sent, rs_tries, ra_received;
    uint64_t rs_next_ms;
} net6_info_t;

void net6_init(void);
void net6_poll(void);
bool net6_ready(void);
const net6_info_t *net6_info(void);
void net6_status(stream_t *out);

bool net6_parse(const char *s, net6_addr_t *out);
void net6_format(char *buf, size_t cap, const net6_addr_t *addr);
bool net6_is_loopback(const net6_addr_t *a);
bool net6_is_unspecified(const net6_addr_t *a);

/* UDP6 sockets are a small fixed table, independent of the IPv4 table. */
int  net6_socket(void);
void net6_close(int id);
int  net6_bind(int id, uint16_t port);
int  net6_sendto(int id, const void *buf, size_t len,
                 const net6_addr_t *dst, uint16_t port);
long net6_recvfrom(int id, void *buf, size_t len,
                   net6_addr_t *src, uint16_t *port, uint32_t timeout_ms);

/* ICMPv6 echo.  `::1` is answered internally; a link-local peer must answer
 * neighbour discovery before the first echo can be sent. */
int net6_ping(const char *address, int count, stream_t *out);

/* Called by the Ethernet core and the IPv6 self-test. */
void net6_input(const uint8_t src_mac[6], const uint8_t *pkt, size_t len);
bool net6_selftest(void);

#endif /* SPIRAL_NET6_H */
