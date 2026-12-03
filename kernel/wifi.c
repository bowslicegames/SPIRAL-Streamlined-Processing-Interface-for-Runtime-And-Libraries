/* Spiral - 802.11 MAC over a test radio
 *
 * Frames are real 802.11 management/data frames (wifi80211.c).  Two transports
 * carry them: the PCI ivshmem test radio when QEMU provides one and a host
 * peer is present, otherwise a deterministic in-kernel radio with the same
 * frame parser.  The latter is not a hardware driver and does not pretend to
 * be one; the former is a PCI driver whose transport is shared memory.
 */
#include "wifi.h"
#include "wifi80211.h"
#include "net.h"

typedef struct {
    wifi_ap_t ap;
    const char *psk;
} test_ap_t;

static const test_ap_t test_aps[] = {
    { { "Spiral-Lab",  { 0x02, 0x11, 0x22, 0x33, 0x44, 0x01 }, -41, 1, true },  "spiral123" },
    { { "Spiral-Guest",{ 0x02, 0x11, 0x22, 0x33, 0x44, 0x02 }, -57, 6, false }, NULL },
    { { "Cafe-5G",     { 0x02, 0x11, 0x22, 0x33, 0x44, 0x03 }, -68, 36, true }, "coffee123" },
    { { "Lab-IoT",     { 0x02, 0x11, 0x22, 0x33, 0x44, 0x04 }, -76, 11, true }, "iot-lab" },
};

static wifi_info_t wi;
static uint16_t frame_seq;

static int ap_count(void) { return (int)(sizeof test_aps / sizeof test_aps[0]); }

static const test_ap_t *ap_by_ssid(const char *ssid) {
    if (!ssid) return NULL;
    for (int i = 0; i < ap_count(); i++)
        if (!strcmp(test_aps[i].ap.ssid, ssid)) return &test_aps[i];
    return NULL;
}

static long software_radio(const uint8_t *req, size_t len, uint8_t *reply,
                           size_t cap) {
    wifi_frame_t f;
    if (!wifi_frame_parse(req, len, &f)) return -1;
    char ssid[WIFI_80211_SSID_MAX];
    ssid[0] = 0;

    if (f.type == WIFI_FC_TYPE_MGMT) {
        if (f.subtype == WIFI_MGMT_PROBE_REQ) {
            const uint8_t *ies = NULL;
            size_t ies_len = 0;
            if (!wifi_frame_ies(&f, &ies, &ies_len) ||
                !wifi_ie_ssid(ies, ies_len, ssid, sizeof ssid))
                strcpy(ssid, "Spiral-Lab");
            const test_ap_t *t = ap_by_ssid(ssid);
            if (!t) return -1;
            return (long)wifi_frame_probe_resp(reply, cap, f.src, t->ap.bssid,
                                                t->ap.ssid, t->ap.channel,
                                                t->ap.secure, f.seq);
        }
        if (f.subtype == WIFI_MGMT_AUTH) {
            const uint8_t *bssid = f.bssid;
            return (long)wifi_frame_auth(reply, cap, WIFI_MGMT_AUTH, f.src,
                                          bssid, bssid, f.seq, 0, 2, 0);
        }
        if (f.subtype == WIFI_MGMT_ASSOC_REQ) {
            const uint8_t *bssid = f.bssid;
            return (long)wifi_frame_assoc_resp(reply, cap, f.src, bssid, bssid,
                                                f.seq, 0, 1);
        }
        if (f.subtype == WIFI_MGMT_DEAUTH)
            return (long)wifi_frame_deauth(reply, cap, f.src, f.bssid, f.bssid,
                                             f.seq, 3);
        return -1;
    }

    if (f.type == WIFI_FC_TYPE_DATA) {
        if (f.body_len < 8) return -1;
        uint16_t ethertype = (uint16_t)(((uint16_t)f.body[6] << 8) | f.body[7]);
        size_t payload_len = f.body_len - 8;
        return (long)wifi_frame_data(reply, cap, f.src, f.bssid, f.bssid,
                                      f.seq, ethertype, f.body + 8,
                                      payload_len);
    }
    return -1;
}

static long radio_exchange(const uint8_t *req, size_t len, uint8_t *reply,
                           size_t cap, uint32_t timeout_ms) {
    if (wi.pci) return wifi_pci_send(req, len, reply, cap, timeout_ms);
    return software_radio(req, len, reply, cap);
}

void wifi_init(void) {
    uint8_t zero[6] = { 0 };
    memset(&wi, 0, sizeof wi);
    wi.present = true;
    frame_seq = 0;
    const net_info_t *n = net_info();
    if (n && memcmp(n->mac, zero, 6)) memcpy(wi.mac, n->mac, 6);
    else memcpy(wi.mac, (const uint8_t[]){ 0x02, 0x00, 0x00, 0x00, 0x00, 0xAA }, 6);
    strncpy(wi.state, "idle", sizeof wi.state - 1);
    if (wifi_pci_init()) {
        wi.pci = true;
        wi.backend = "ivshmem 802.11 test radio (1af4:1110)";
    } else {
        wi.pci = false;
        wi.backend = "test-radio (no 802.11 hardware present)";
    }
}

const wifi_info_t *wifi_info(void) { return &wi; }

static bool ap_from_frame(const wifi_frame_t *f, const test_ap_t *t,
                          wifi_ap_t *out) {
    char ssid[WIFI_80211_SSID_MAX];
    uint8_t channel = 0;
    const uint8_t *ies = NULL;
    size_t ies_len = 0;
    if (!wifi_frame_ies(f, &ies, &ies_len)) return false;
    if (!wifi_ie_ssid(ies, ies_len, ssid, sizeof ssid)) return false;
    if (!wifi_ie_channel(ies, ies_len, &channel)) return false;
    memset(out, 0, sizeof *out);
    strncpy(out->ssid, ssid, sizeof out->ssid - 1);
    out->ssid[sizeof out->ssid - 1] = 0;
    memcpy(out->bssid, f->bssid, 6);
    out->rssi = t ? t->ap.rssi : -50;
    out->channel = channel;
    out->secure = wifi_ie_has_rsn(ies, ies_len);
    return true;
}

int wifi_scan(wifi_ap_t *out, int max) {
    if (!wi.present || !out || max <= 0) return 0;
    int n = 0;
    wi.scans++;

    if (wi.pci) {
        for (int i = 0; i < ap_count() && n < max; i++) {
            uint8_t req[WIFI_80211_MAX], reply[WIFI_80211_MAX];
            size_t rlen = wifi_frame_probe_req(req, sizeof req, wi.mac,
                                                test_aps[i].ap.ssid,
                                                ++frame_seq);
            if (!rlen) continue;
            long r = radio_exchange(req, rlen, reply, sizeof reply, 400);
            if (r < WIFI_80211_HDR + WIFI_80211_FCS) continue;
            wi.frames_tx++;
            wi.frames_rx++;
            wifi_frame_t f;
            if (!wifi_frame_parse(reply, (size_t)r, &f)) continue;
            if (f.type != WIFI_FC_TYPE_MGMT ||
                (f.subtype != WIFI_MGMT_PROBE_RESP &&
                 f.subtype != WIFI_MGMT_BEACON))
                continue;
            wifi_ap_t ap;
            if (ap_from_frame(&f, &test_aps[i], &ap) && n < max) out[n++] = ap;
        }
    } else {
        for (int i = 0; i < ap_count() && n < max; i++) {
            uint8_t frame[WIFI_80211_MAX];
            size_t len = wifi_frame_beacon(frame, sizeof frame,
                                           test_aps[i].ap.bssid,
                                           test_aps[i].ap.ssid,
                                           test_aps[i].ap.channel,
                                           test_aps[i].ap.secure, ++frame_seq);
            if (!len) continue;
            wifi_frame_t f;
            if (!wifi_frame_parse(frame, len, &f)) continue;
            wifi_ap_t ap;
            if (!ap_from_frame(&f, &test_aps[i], &ap)) continue;
            ap.rssi = test_aps[i].ap.rssi;
            out[n++] = ap;
        }
        wi.frames_tx += (uint32_t)n;
        wi.frames_rx += (uint32_t)n;
    }

    if (!wi.connected) strncpy(wi.state, "idle", sizeof wi.state - 1);
    return n;
}

static bool parse_auth_ok(const uint8_t *reply, size_t len) {
    wifi_frame_t f;
    if (!wifi_frame_parse(reply, len, &f)) return false;
    if (f.type != WIFI_FC_TYPE_MGMT || f.subtype != WIFI_MGMT_AUTH ||
        f.body_len < 6)
        return false;
    return (f.body[4] == 0 && f.body[5] == 0);
}

static bool parse_deauth_ok(const uint8_t *reply, size_t len,
                            const uint8_t bssid[6]) {
    wifi_frame_t f;
    if (!wifi_frame_parse(reply, len, &f)) return false;
    if (f.type != WIFI_FC_TYPE_MGMT || f.subtype != WIFI_MGMT_DEAUTH ||
        f.body_len < 2 || memcmp(f.bssid, bssid, 6))
        return false;
    uint16_t reason = (uint16_t)(f.body[0] | ((uint16_t)f.body[1] << 8));
    return reason != 0;
}

static bool parse_assoc_ok(const uint8_t *reply, size_t len, uint16_t *aid) {
    wifi_frame_t f;
    if (!wifi_frame_parse(reply, len, &f)) return false;
    if (f.type != WIFI_FC_TYPE_MGMT || f.subtype != WIFI_MGMT_ASSOC_RESP ||
        f.body_len < 6)
        return false;
    if (f.body[2] != 0 || f.body[3] != 0) return false;
    if (aid) *aid = (uint16_t)(f.body[4] | ((uint16_t)f.body[5] << 8));
    return true;
}

bool wifi_connect(const char *ssid, const char *psk) {
    if (!wi.present || !ssid || !*ssid) return false;
    const test_ap_t *t = ap_by_ssid(ssid);
    if (!t) {
        wi.failures++;
        strncpy(wi.state, "no such network", sizeof wi.state - 1);
        return false;
    }
    if (t->ap.secure && (!psk || strcmp(t->psk, psk))) {
        wi.failures++;
        strncpy(wi.state, "auth failed", sizeof wi.state - 1);
        return false;
    }

    uint8_t req[WIFI_80211_MAX], reply[WIFI_80211_MAX];
    memcpy(wi.bssid, t->ap.bssid, 6);
    size_t len = wifi_frame_auth(req, sizeof req, WIFI_MGMT_AUTH, t->ap.bssid,
                                  wi.mac, t->ap.bssid, ++frame_seq, 0, 1, 0);
    if (!len) return false;
    long r = radio_exchange(req, len, reply, sizeof reply, 500);
    if (r < 0 || !parse_auth_ok(reply, (size_t)r)) {
        wi.failures++;
        strncpy(wi.state, "auth failed", sizeof wi.state - 1);
        return false;
    }
    wi.frames_tx++;
    wi.frames_rx++;

    len = wifi_frame_assoc_req(req, sizeof req, t->ap.bssid, wi.mac,
                                t->ap.bssid, ssid, ++frame_seq);
    if (!len) return false;
    r = radio_exchange(req, len, reply, sizeof reply, 500);
    uint16_t aid = 0;
    if (r < 0 || !parse_assoc_ok(reply, (size_t)r, &aid)) {
        wi.failures++;
        strncpy(wi.state, "association failed", sizeof wi.state - 1);
        return false;
    }
    wi.frames_tx++;
    wi.frames_rx++;

    wi.connected = true;
    wi.secure = t->ap.secure;
    wi.rssi = t->ap.rssi;
    wi.channel = t->ap.channel;
    wi.aid = aid;
    strncpy(wi.ssid, ssid, sizeof wi.ssid - 1);
    wi.ssid[sizeof wi.ssid - 1] = 0;
    strncpy(wi.state, "associated", sizeof wi.state - 1);
    wi.connects++;
    return true;
}

void wifi_disconnect(void) {
    if (!wi.connected) return;
    uint8_t req[WIFI_80211_MAX], reply[WIFI_80211_MAX];
    size_t len = wifi_frame_deauth(req, sizeof req, wi.bssid, wi.mac, wi.bssid,
                                     ++frame_seq, 3);
    wi.deauth_ok = false;
    if (len) {
        long r = radio_exchange(req, len, reply, sizeof reply, 30);
        wi.frames_tx++;
        if (r > 0) {
            wi.frames_rx++;
            wi.deauth_ok = parse_deauth_ok(reply, (size_t)r, wi.bssid);
        }
    }
    wi.connected = false;
    wi.secure = false;
    wi.aid = 0;
    wi.ssid[0] = 0;
    wi.rssi = 0;
    wi.channel = 0;
    memset(wi.bssid, 0, 6);
    strncpy(wi.state, "disconnected", sizeof wi.state - 1);
}

static bool wifi_data_echo(const void *payload, size_t len) {
    if (!wi.connected || !payload || len > 64) return false;
    uint8_t req[WIFI_80211_MAX], reply[WIFI_80211_MAX];
    size_t n = wifi_frame_data(req, sizeof req, wi.bssid, wi.mac, wi.bssid,
                                ++frame_seq, WIFI_ETH_TEST, payload, len);
    if (!n) return false;
    long r = radio_exchange(req, n, reply, sizeof reply, 500);
    if (r < 0) { kprintf("wifi data: no reply\n"); return false; }
    wi.frames_tx++;
    wi.frames_rx++;
    wifi_frame_t f;
    if (!wifi_frame_parse(reply, (size_t)r, &f)) {
        kprintf("wifi data: reply parse failed (%ld)\n", r);
        return false;
    }
    if (f.type != WIFI_FC_TYPE_DATA || f.body_len != len + 8 ||
        f.body[6] != (uint8_t)(WIFI_ETH_TEST >> 8) ||
        f.body[7] != (uint8_t)WIFI_ETH_TEST ||
        memcmp(f.body + 8, payload, len)) {
        kprintf("wifi data: reply type=%u body=%zu bytes=%02x %02x want=%04x\n",
                f.type, f.body_len, f.body[6], f.body[7], WIFI_ETH_TEST);
        return false;
    }
    wi.data_tx++;
    wi.data_rx++;
    return true;
}

void wifi_status(stream_t *out) {
    if (!wi.present) {
        stream_printf(out, "wifi: no radio\n");
        return;
    }
    stream_printf(out, "wifi: %s\n", wi.backend);
    if (wi.connected) {
        stream_printf(out, "  state %s, ssid %s, %d dBm, channel %u, %s, aid %u\n",
                      wi.state, wi.ssid, wi.rssi, wi.channel,
                      wi.secure ? "PSK" : "open", wi.aid);
    } else {
        stream_printf(out, "  state %s\n", wi.state);
    }
    stream_printf(out, "  scans %lu, associations %lu, failures %lu\n",
                  (unsigned long)wi.scans, (unsigned long)wi.connects,
                  (unsigned long)wi.failures);
    stream_printf(out, "  802.11 frames %lu tx / %lu rx, data %lu / %lu\n",
                  (unsigned long)wi.frames_tx, (unsigned long)wi.frames_rx,
                  (unsigned long)wi.data_tx, (unsigned long)wi.data_rx);
}

bool wifi_selftest(void) {
    wifi_init();
    bool ok = wifi_frame_selftest();
    if (!ok) kprintf("wifi selftest: frame codec failed\n");
    wifi_ap_t aps[WIFI_MAX_APS];
    int n = wifi_scan(aps, WIFI_MAX_APS);
    if (n < 3) kprintf("wifi selftest: scan found %d\n", n);

    if (wi.pci) {
        if (n < 1) ok = false;
        if (!wifi_connect("Spiral-Lab", "spiral123")) ok = false;
        if (!wi.connected || wi.aid == 0) ok = false;
        if (!wifi_data_echo("wifi-data-frame", 15)) ok = false;
        wifi_disconnect();
        if (wi.connected || !wi.deauth_ok) ok = false;
        if (wifi_connect("Spiral-Lab", "wrong")) ok = false;
    } else {
        if (n < 3) ok = false;
        if (wifi_connect("Spiral-Guest", NULL)) wifi_disconnect();
        else { kprintf("wifi selftest: open connect failed\n"); ok = false; }
        if (wifi_connect("Spiral-Lab", "wrong")) ok = false;
        if (!wifi_connect("Spiral-Lab", "spiral123")) {
            kprintf("wifi selftest: secure connect failed\n");
            ok = false;
        }
        if (!wi.connected || strcmp(wi.ssid, "Spiral-Lab") ||
            wi.aid == 0)
            ok = false;
        if (!wifi_data_echo("wifi-data-frame", 15)) {
            kprintf("wifi selftest: data echo failed\n");
            ok = false;
        }
        wifi_disconnect();
        if (wi.connected || !wi.deauth_ok) ok = false;
    }
    return ok;
}
