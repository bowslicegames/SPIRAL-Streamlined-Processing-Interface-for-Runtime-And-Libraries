/* Spiral - WiFi control plane
 *
 * The machine has no emulated 802.11 NIC, so this module exposes the same
 * scan/associate/disconnect API a hardware driver would provide and backs it
 * with a deterministic test radio.  The API is the useful part: a future
 * PCI/USB driver can replace the radio backend without changing the shell or
 * desktop callers.  It does not claim to put IPv4/IPv6 over a radio.
 */
#ifndef SPIRAL_WIFI_H
#define SPIRAL_WIFI_H

#include "kernel.h"
#include "fs.h"

#define WIFI_MAX_APS 8
#define WIFI_SSID_MAX 33

typedef struct {
    char     ssid[WIFI_SSID_MAX];
    uint8_t  bssid[6];
    int8_t   rssi;
    uint8_t  channel;
    bool     secure;
} wifi_ap_t;

typedef struct {
    bool     present;
    bool     connected;
    bool     secure;
    char     ssid[WIFI_SSID_MAX];
    char     state[24];
    int8_t   rssi;
    uint8_t  channel;
    uint32_t scans, connects, failures;
    const char *backend;
} wifi_info_t;

void wifi_init(void);
const wifi_info_t *wifi_info(void);
int  wifi_scan(wifi_ap_t *out, int max);
bool wifi_connect(const char *ssid, const char *psk);
void wifi_disconnect(void);
void wifi_status(stream_t *out);
bool wifi_selftest(void);

#endif /* SPIRAL_WIFI_H */
