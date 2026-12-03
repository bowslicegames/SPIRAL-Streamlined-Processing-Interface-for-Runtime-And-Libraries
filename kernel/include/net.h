/* Spiral - network stack
 *
 * Two Ethernet backends -- an Intel 82540EM (e1000) and a Realtek RTL8139
 * -- behind a small IPv4 stack: ARP, ICMP, UDP, TCP, DHCP, DNS and HTTP.
 * Sockets are a bounded table owned by the kernel; the shell, the desktop
 * and the Linux personality all use the same API, so a foreign binary gets
 * exactly the networking the UI shows.
 *
 * Everything is polling based: there is no IRQ handler for either NIC, so
 * `net_poll()` drains the receive ring and runs the TCP timers.  Any blocking
 * call pumps it while it waits.
 */
#ifndef SPIRAL_NET_H
#define SPIRAL_NET_H

#include "kernel.h"
#include "fs.h"

#define NET_MAX_SOCKETS 12
#define NET_MTU         1500
#define NET_FRAME_MAX   1600
#define NET_HOST_MAX    96

typedef struct {
    bool     present;
    uint16_t vendor, device;
    uint8_t  mac[6];
    uint8_t  ip[4], mask[4], gw[4], dns[4];
    bool     dhcp;
    bool     link_up;
    uint8_t  irq;
    char     model[32];
    char     dhcp_state[20];
    bool     firewall_in, firewall_icmp, firewall_out;
    uint64_t rx_packets, tx_packets, rx_bytes, tx_bytes, rx_dropped, tx_errors;
    uint64_t arp_hits, arp_misses;
    uint32_t lease_s;
} net_info_t;

/* Lifecycle and polling. */
bool  net_init(void);
bool  net_ready(void);
void  net_poll(void);
const net_info_t *net_info(void);
void  net_status(stream_t *out);

/* Configuration.  All of these are also reachable from the Network window. */
bool net_dhcp(void);
bool net_set_static(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4]);
void net_set_dns(const uint8_t dns[4]);
bool net_parse_ip(const char *s, uint8_t out[4]);
void net_format_ip(char *buf, size_t cap, const uint8_t ip[4]);
void net_set_firewall(bool block_inbound, bool block_icmp);
void net_set_firewall_out(bool block_outbound);

/* Diagnostics. */
int  net_ping(const uint8_t ip[4], int count, uint32_t *rtt_ms, stream_t *out);
int  net_resolve(const char *name, uint8_t out[4], uint32_t timeout_ms);

/* Sockets.  Ids index a fixed table, so they are stable and bounded. */
typedef enum { NET_TCP = 1, NET_UDP = 2 } net_sock_type;
enum { TCP_CLOSED = 0, TCP_SYN_SENT, TCP_SYN_RCVD, TCP_ESTABLISHED,
       TCP_FIN_WAIT, TCP_CLOSE_WAIT, TCP_LAST_ACK, TCP_LISTEN };

typedef struct {
    int      id;
    uint8_t  type;
    uint8_t  state;
    uint8_t  peer[4];
    uint16_t lport, rport;
    uint32_t rx_bytes, tx_bytes;
} net_sock_row_t;

int  net_socket(net_sock_type type);
void net_close(int id);
int  net_shutdown(int id, int how);
int  net_bind(int id, uint16_t port);
int  net_listen(int id);
int  net_connect(int id, const uint8_t ip[4], uint16_t port, uint32_t timeout_ms);
int  net_accept(int id, uint8_t peer[4], uint16_t *peer_port, uint32_t timeout_ms);
long net_send(int id, const void *buf, size_t len);
long net_recv(int id, void *buf, size_t len, uint32_t timeout_ms);
int  net_sendto(int id, const void *buf, size_t len, const uint8_t ip[4], uint16_t port);
long net_recvfrom(int id, void *buf, size_t len, uint8_t ip[4], uint16_t *port,
                  uint32_t timeout_ms);
bool net_socket_alive(int id);
int  net_socket_type(int id);
int  net_local_port(int id);
int  net_sockets_snapshot(net_sock_row_t *rows, int max);

/* HTTP client: fetch a URL into `body`.  Returns 0 for a complete 2xx/3xx
 * response, negative errno otherwise, and always fills `status` (0 when no
 * response arrived) and `body_len`. */
int  http_fetch(const char *url, char *body, size_t cap, size_t *body_len,
                int *status, char *content_type, size_t ct_cap);
bool http_url_parse(const char *url, char *host, size_t host_cap, uint16_t *port,
                    char *path, size_t path_cap);

/* HTTP server: serves files from a directory to inbound connections. */
int  http_server_start(uint16_t port, const char *root);
void http_server_stop(void);
bool http_server_running(uint16_t *port);
void http_server_set_root(const char *root);
const char *http_server_root(void);
uint64_t http_server_hits(void);

int  net_selftest(stream_t *out);

#endif /* SPIRAL_NET_H */
