/* Spiral - WiFi control plane backed by a deterministic test radio */
#include "wifi.h"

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

static int ap_count(void) { return (int)(sizeof test_aps / sizeof test_aps[0]); }

void wifi_init(void) {
    memset(&wi, 0, sizeof wi);
    wi.present = true;
    wi.backend = "test-radio (no 802.11 hardware present)";
    strncpy(wi.state, "idle", sizeof wi.state - 1);
}

const wifi_info_t *wifi_info(void) { return &wi; }

int wifi_scan(wifi_ap_t *out, int max) {
    if (!wi.present || !out || max <= 0) return 0;
    int n = ap_count();
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = test_aps[i].ap;
    wi.scans++;
    if (!wi.connected) strncpy(wi.state, "idle", sizeof wi.state - 1);
    return n;
}

bool wifi_connect(const char *ssid, const char *psk) {
    if (!wi.present || !ssid || !*ssid) return false;
    for (int i = 0; i < ap_count(); i++) {
        const test_ap_t *t = &test_aps[i];
        if (strcmp(t->ap.ssid, ssid)) continue;
        if (t->ap.secure && (!psk || strcmp(t->psk, psk))) {
            wi.failures++;
            strncpy(wi.state, "auth failed", sizeof wi.state - 1);
            return false;
        }
        wi.connected = true;
        wi.secure = t->ap.secure;
        wi.rssi = t->ap.rssi;
        wi.channel = t->ap.channel;
        strncpy(wi.ssid, ssid, sizeof wi.ssid - 1);
        wi.ssid[sizeof wi.ssid - 1] = 0;
        strncpy(wi.state, "associated", sizeof wi.state - 1);
        wi.connects++;
        return true;
    }
    wi.failures++;
    strncpy(wi.state, "no such network", sizeof wi.state - 1);
    return false;
}

void wifi_disconnect(void) {
    if (!wi.connected) return;
    wi.connected = false;
    wi.secure = false;
    wi.ssid[0] = 0;
    wi.rssi = 0;
    wi.channel = 0;
    strncpy(wi.state, "disconnected", sizeof wi.state - 1);
}

void wifi_status(stream_t *out) {
    if (!wi.present) {
        stream_printf(out, "wifi: no radio\n");
        return;
    }
    stream_printf(out, "wifi: %s\n", wi.backend);
    if (wi.connected)
        stream_printf(out, "  state %s, ssid %s, %d dBm, channel %u, %s\n",
                      wi.state, wi.ssid, wi.rssi, wi.channel,
                      wi.secure ? "WPA2" : "open");
    else
        stream_printf(out, "  state %s\n", wi.state);
    stream_printf(out, "  scans %lu, associations %lu, failures %lu\n",
                  (unsigned long)wi.scans, (unsigned long)wi.connects,
                  (unsigned long)wi.failures);
}

bool wifi_selftest(void) {
    wifi_init();
    wifi_ap_t aps[WIFI_MAX_APS];
    int n = wifi_scan(aps, WIFI_MAX_APS);
    bool ok = n >= 3;
    if (wifi_connect("Spiral-Guest", NULL)) wifi_disconnect();
    else ok = false;
    if (wifi_connect("Spiral-Lab", "wrong")) ok = false;
    if (!wifi_connect("Spiral-Lab", "spiral123")) ok = false;
    if (!wifi_info()->connected || strcmp(wifi_info()->ssid, "Spiral-Lab")) ok = false;
    wifi_disconnect();
    if (wifi_info()->connected) ok = false;
    return ok;
}
