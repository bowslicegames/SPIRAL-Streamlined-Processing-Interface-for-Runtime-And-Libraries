/* Spiral - 802.11 frame codec
 *
 * These are real management/data frame layouts, not an Ethernet-shaped
 * placeholder: frame control, duration, three addresses, sequence control,
 * information elements, LLC/SNAP and the 32-bit FCS.  The test radio carries
 * these bytes over a PCI shared-memory transport.
 */
#ifndef SPIRAL_WIFI80211_H
#define SPIRAL_WIFI80211_H

#include "kernel.h"

#define WIFI_80211_HDR      24
#define WIFI_80211_FCS       4
#define WIFI_80211_MAX    1600
#define WIFI_80211_BODY   (WIFI_80211_MAX - WIFI_80211_HDR - WIFI_80211_FCS)
#define WIFI_80211_SSID_MAX 33

#define WIFI_FC_TYPE_MGMT 0
#define WIFI_FC_TYPE_DATA 2

#define WIFI_MGMT_ASSOC_REQ   0x00
#define WIFI_MGMT_ASSOC_RESP  0x01
#define WIFI_MGMT_PROBE_REQ   0x04
#define WIFI_MGMT_PROBE_RESP  0x05
#define WIFI_MGMT_BEACON      0x08
#define WIFI_MGMT_AUTH        0x0B
#define WIFI_MGMT_DEAUTH      0x0C

#define WIFI_IE_SSID   0
#define WIFI_IE_RATES  1
#define WIFI_IE_DS     3
#define WIFI_IE_RSN   48

#define WIFI_ETH_IPV4 0x0800
#define WIFI_ETH_IPV6 0x86DD
#define WIFI_ETH_TEST 0x88B5   /* local experimental EtherType for the radio test */

typedef struct {
    uint8_t  type;              /* 0 management, 2 data */
    uint8_t  subtype;           /* management subtype, or 0 for data */
    uint8_t  flags;             /* second frame-control byte */
    bool     to_ds, from_ds;
    uint8_t  dst[6], src[6], bssid[6];
    uint16_t seq;
    const uint8_t *body;        /* after the 24-byte header, before the FCS */
    size_t   body_len;
} wifi_frame_t;

uint32_t wifi_crc32(const void *data, size_t len);

/* Build a frame and append its little-endian FCS.  Returns the frame length
 * including the FCS, or 0 when the buffer is too small. */
size_t wifi_frame_build(uint8_t *buf, size_t cap, uint8_t type, uint8_t subtype,
                        uint8_t flags, const uint8_t dst[6],
                        const uint8_t src[6], const uint8_t bssid[6],
                        uint16_t seq, const void *body, size_t body_len);

/* Parse and verify the FCS.  The returned pointers point into `buf`. */
bool wifi_frame_parse(const uint8_t *buf, size_t len, wifi_frame_t *out);

/* The information-element area starts after the fixed fields: 12 bytes for a
 * beacon/probe response, 0 for a probe request, 4 for an association
 * request and 6 for an association response. */
bool wifi_frame_ies(const wifi_frame_t *f, const uint8_t **ies, size_t *len);

bool wifi_ie_find(const uint8_t *ies, size_t len, uint8_t id,
                  const uint8_t **data, size_t *data_len);
bool wifi_ie_ssid(const uint8_t *ies, size_t len, char *ssid, size_t cap);
bool wifi_ie_channel(const uint8_t *ies, size_t len, uint8_t *channel);
bool wifi_ie_has_rsn(const uint8_t *ies, size_t len);

size_t wifi_frame_beacon(uint8_t *buf, size_t cap, const uint8_t bssid[6],
                         const char *ssid, uint8_t channel, bool secure,
                         uint16_t seq);
size_t wifi_frame_probe_resp(uint8_t *buf, size_t cap, const uint8_t dst[6],
                             const uint8_t bssid[6], const char *ssid,
                             uint8_t channel, bool secure, uint16_t seq);
size_t wifi_frame_probe_req(uint8_t *buf, size_t cap, const uint8_t src[6],
                            const char *ssid, uint16_t seq);
size_t wifi_frame_auth(uint8_t *buf, size_t cap, uint8_t subtype,
                       const uint8_t dst[6], const uint8_t src[6],
                       const uint8_t bssid[6], uint16_t seq, uint16_t algo,
                       uint16_t auth_seq, uint16_t status);
size_t wifi_frame_deauth(uint8_t *buf, size_t cap, const uint8_t dst[6],
                         const uint8_t src[6], const uint8_t bssid[6],
                         uint16_t seq, uint16_t reason);
size_t wifi_frame_assoc_req(uint8_t *buf, size_t cap, const uint8_t dst[6],
                            const uint8_t src[6], const uint8_t bssid[6],
                            const char *ssid, uint16_t seq);
size_t wifi_frame_assoc_resp(uint8_t *buf, size_t cap, const uint8_t dst[6],
                             const uint8_t src[6], const uint8_t bssid[6],
                             uint16_t seq, uint16_t status, uint16_t aid);
size_t wifi_frame_data(uint8_t *buf, size_t cap, const uint8_t dst[6],
                       const uint8_t src[6], const uint8_t bssid[6],
                       uint16_t seq, uint16_t ethertype,
                       const void *payload, size_t len);

bool wifi_frame_selftest(void);

#endif /* SPIRAL_WIFI80211_H */
