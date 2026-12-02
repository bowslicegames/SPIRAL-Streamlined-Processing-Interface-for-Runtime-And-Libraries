/* Spiral - interfaces shared by the network modules. */
#ifndef SPIRAL_NET_INTERNAL_H
#define SPIRAL_NET_INTERNAL_H

#include "net.h"

#define NET_PROTO_ICMP 1
#define NET_PROTO_TCP  6
#define NET_PROTO_UDP  17

/* IPv4 output: builds the header, resolves the next hop and transmits.
 * `dst` may be 255.255.255.255 or a subnet broadcast. */
bool net_ip_send(uint8_t proto, const uint8_t dst[4], const void *payload, size_t len);

/* Ones-complement checksum over the pseudo header plus the segment. */
uint16_t net_l4_checksum(const uint8_t src[4], const uint8_t dst[4], uint8_t proto,
                         const void *seg, size_t len);

bool net_is_broadcast(const uint8_t ip[4]);
bool net_link_send(const void *data, size_t len);

/* Mutable view for the configuration and DHCP code. */
net_info_t *net_info_mut(void);
extern bool net_connecting;
uint32_t net_random(void);

/* Implemented in net_sock.c, called from the core. */
void net_udp_input(const uint8_t src[4], const void *seg, size_t len);
void net_tcp_input(const uint8_t src[4], const void *seg, size_t len);
void net_sock_poll(void);
void net_sock_shutdown(void);
void net_dhcp_start(void);
bool net_dhcp_renew(uint32_t timeout_ms);
void net_dhcp_stop(void);
bool net_dhcp_bound(void);
int  net_sock_selftest(stream_t *out);

/* Implemented in net_http.c. */
void net_http_poll(void);
int  net_http_selftest(stream_t *out);

#endif /* SPIRAL_NET_INTERNAL_H */
