/* Spiral - 802.11 MAC and radio drivers
 *
 * QEMU has no hardware 802.11 NIC.  This module builds and parses real
 * 802.11 management/data frames and carries them over one of two backends:
 * the PCI ivshmem test radio (when a host peer is present) or a
 * deterministic in-kernel radio.  Neither claims a hardware Wi-Fi driver or
 * IP-over-WiFi data path; the shell and desktop use the same API either way.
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
    bool     pci;
    bool     deauth_ok;
    char     ssid[WIFI_SSID_MAX];
    char     state[24];
    int8_t   rssi;
    uint8_t  channel;
    uint8_t  mac[6];
    uint8_t  bssid[6];
    uint16_t aid;
    uint32_t scans, connects, failures;
    uint32_t frames_tx, frames_rx, data_tx, data_rx;
    const char *backend;
} wifi_info_t;

void wifi_init(void);
const wifi_info_t *wifi_info(void);
int  wifi_scan(wifi_ap_t *out, int max);
bool wifi_connect(const char *ssid, const char *psk);
void wifi_disconnect(void);
void wifi_status(stream_t *out);
bool wifi_selftest(void);

/* PCI 802.11 test-radio transport: QEMU ivshmem-plain (1af4:1110).  The
 * functions return false/-1 when no PCI radio or host peer is present. */
bool wifi_pci_init(void);
bool wifi_pci_ready(void);
long wifi_pci_send(const void *frame, size_t len, void *reply, size_t cap,
                   uint32_t timeout_ms);

#endif /* SPIRAL_WIFI_H */
