/* Spiral - 802.11 management and data frame codec */
#include "wifi80211.h"

static uint32_t rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void wr16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

uint32_t wifi_crc32(const void *data, size_t len) {
    const uint8_t *p = data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return ~crc;
}

size_t wifi_frame_build(uint8_t *buf, size_t cap, uint8_t type, uint8_t subtype,
                        uint8_t flags, const uint8_t dst[6],
                        const uint8_t src[6], const uint8_t bssid[6],
                        uint16_t seq, const void *body, size_t body_len) {
    if (!buf || !dst || !src || !bssid) return 0;
    if (body_len > WIFI_80211_BODY) return 0;
    if (cap < WIFI_80211_HDR + body_len + WIFI_80211_FCS) return 0;

    memset(buf, 0, WIFI_80211_HDR);
    buf[0] = (uint8_t)((subtype << 4) | ((type & 3) << 2));
    buf[1] = flags;
    memcpy(buf + 4, dst, 6);
    memcpy(buf + 10, src, 6);
    memcpy(buf + 16, bssid, 6);
    wr16le(buf + 22, (uint16_t)((seq & 0x0FFF) << 4));
    if (body_len) memcpy(buf + WIFI_80211_HDR, body, body_len);
    size_t n = WIFI_80211_HDR + body_len;
    wr32le(buf + n, wifi_crc32(buf, n));
    return n + WIFI_80211_FCS;
}

bool wifi_frame_parse(const uint8_t *buf, size_t len, wifi_frame_t *out) {
    if (!buf || !out || len < WIFI_80211_HDR + WIFI_80211_FCS) return false;
    uint32_t stored = rd32le(buf + len - WIFI_80211_FCS);
    if (wifi_crc32(buf, len - WIFI_80211_FCS) != stored) return false;
    uint16_t fc = (uint16_t)(buf[0] | ((uint16_t)buf[1] << 8));
    if ((fc & 3) != 0) return false;
    memset(out, 0, sizeof *out);
    out->type = (uint8_t)((fc >> 2) & 3);
    out->subtype = (uint8_t)((fc >> 4) & 0x0F);
    out->flags = buf[1];
    out->to_ds = (buf[1] & 1) != 0;
    out->from_ds = (buf[1] & 2) != 0;
    memcpy(out->dst, buf + 4, 6);
    memcpy(out->src, buf + 10, 6);
    memcpy(out->bssid, buf + 16, 6);
    out->seq = (uint16_t)((buf[22] | ((uint16_t)buf[23] << 8)) >> 4);
    out->body = buf + WIFI_80211_HDR;
    out->body_len = len - WIFI_80211_HDR - WIFI_80211_FCS;
    return true;
}

bool wifi_frame_ies(const wifi_frame_t *f, const uint8_t **ies, size_t *len) {
    if (!f || !f->body) return false;
    size_t off = 0;
    if (f->type == WIFI_FC_TYPE_MGMT) {
        if (f->subtype == WIFI_MGMT_BEACON || f->subtype == WIFI_MGMT_PROBE_RESP)
            off = 12;
        else if (f->subtype == WIFI_MGMT_PROBE_REQ)
            off = 0;
        else if (f->subtype == WIFI_MGMT_ASSOC_REQ)
            off = 4;
        else if (f->subtype == WIFI_MGMT_ASSOC_RESP)
            off = 6;
        else
            return false;
    } else {
        return false;
    }
    if (f->body_len < off) return false;
    if (ies) *ies = f->body + off;
    if (len) *len = f->body_len - off;
    return true;
}

bool wifi_ie_find(const uint8_t *ies, size_t len, uint8_t id,
                  const uint8_t **data, size_t *data_len) {
    if (!ies) return false;
    size_t off = 0;
    while (off + 2 <= len) {
        uint8_t ie = ies[off];
        size_t n = ies[off + 1];
        if (off + 2 + n > len) return false;
        if (ie == id) {
            if (data) *data = ies + off + 2;
            if (data_len) *data_len = n;
            return true;
        }
        off += 2 + n;
    }
    return false;
}

bool wifi_ie_ssid(const uint8_t *ies, size_t len, char *ssid, size_t cap) {
    if (!ssid || !cap) return false;
    const uint8_t *d = NULL;
    size_t n = 0;
    if (!wifi_ie_find(ies, len, WIFI_IE_SSID, &d, &n) || n >= cap) return false;
    memcpy(ssid, d, n);
    ssid[n] = 0;
    return true;
}

bool wifi_ie_channel(const uint8_t *ies, size_t len, uint8_t *channel) {
    const uint8_t *d = NULL;
    size_t n = 0;
    if (!wifi_ie_find(ies, len, WIFI_IE_DS, &d, &n) || n != 1) return false;
    if (channel) *channel = d[0];
    return true;
}

bool wifi_ie_has_rsn(const uint8_t *ies, size_t len) {
    return wifi_ie_find(ies, len, WIFI_IE_RSN, NULL, NULL);
}

static size_t append_ie(uint8_t *buf, size_t cap, size_t off, uint8_t id,
                        const void *data, size_t len) {
    if (len > 255 || off + 2 + len > cap) return 0;
    buf[off] = id;
    buf[off + 1] = (uint8_t)len;
    if (len) memcpy(buf + off + 2, data, len);
    return off + 2 + len;
}

static const uint8_t rates_ie[] = { WIFI_IE_RATES, 4, 0x82, 0x84, 0x8B, 0x96 };

static size_t capability_body(uint8_t *body, size_t cap, const char *ssid,
                              uint8_t channel, bool secure) {
    if (cap < 12) return 0;
    memset(body, 0, 12);
    wr16le(body + 8, 100);               /* beacon interval */
    wr16le(body + 10, 0x0411);           /* ESS + short slot */
    size_t o = 12;
    const uint8_t *text = (const uint8_t *)(ssid ? ssid : "");
    size_t slen = strlen((const char *)text);
    if (slen > WIFI_80211_SSID_MAX - 1) slen = WIFI_80211_SSID_MAX - 1;
    o = append_ie(body, cap, o, WIFI_IE_SSID, text, slen);
    if (!o) return 0;
    if (o + sizeof rates_ie > cap) return 0;
    memcpy(body + o, rates_ie, sizeof rates_ie);
    o += sizeof rates_ie;
    if (channel) o = append_ie(body, cap, o, WIFI_IE_DS, &channel, 1);
    if (!o) return 0;
    if (secure) o = append_ie(body, cap, o, WIFI_IE_RSN, NULL, 0);
    return o;
}

size_t wifi_frame_beacon(uint8_t *buf, size_t cap, const uint8_t bssid[6],
                         const char *ssid, uint8_t channel, bool secure,
                         uint16_t seq) {
    static const uint8_t broadcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    uint8_t body[WIFI_80211_BODY];
    size_t n = capability_body(body, sizeof body, ssid, channel, secure);
    if (!n) return 0;
    return wifi_frame_build(buf, cap, WIFI_FC_TYPE_MGMT, WIFI_MGMT_BEACON, 0,
                            broadcast, bssid, bssid, seq, body, n);
}

size_t wifi_frame_probe_resp(uint8_t *buf, size_t cap, const uint8_t dst[6],
                             const uint8_t bssid[6], const char *ssid,
                             uint8_t channel, bool secure, uint16_t seq) {
    uint8_t body[WIFI_80211_BODY];
    size_t n = capability_body(body, sizeof body, ssid, channel, secure);
    if (!n) return 0;
    return wifi_frame_build(buf, cap, WIFI_FC_TYPE_MGMT, WIFI_MGMT_PROBE_RESP, 0,
                            dst, bssid, bssid, seq, body, n);
}

size_t wifi_frame_probe_req(uint8_t *buf, size_t cap, const uint8_t src[6],
                            const char *ssid, uint16_t seq) {
    static const uint8_t broadcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    uint8_t body[WIFI_80211_BODY];
    size_t o = 0;
    size_t slen = ssid ? strlen(ssid) : 0;
    if (slen > WIFI_80211_SSID_MAX - 1) slen = WIFI_80211_SSID_MAX - 1;
    o = append_ie(body, sizeof body, o, WIFI_IE_SSID,
                  (const uint8_t *)(ssid ? ssid : ""), slen);
    if (!o || o + sizeof rates_ie > sizeof body) return 0;
    memcpy(body + o, rates_ie, sizeof rates_ie);
    o += sizeof rates_ie;
    return wifi_frame_build(buf, cap, WIFI_FC_TYPE_MGMT, WIFI_MGMT_PROBE_REQ, 0,
                            broadcast, src, broadcast, seq, body, o);
}

static size_t auth_body(uint8_t *body, size_t cap, uint16_t algo,
                        uint16_t seq, uint16_t status) {
    if (cap < 6) return 0;
    wr16le(body, algo);
    wr16le(body + 2, seq);
    wr16le(body + 4, status);
    return 6;
}

size_t wifi_frame_auth(uint8_t *buf, size_t cap, uint8_t subtype,
                       const uint8_t dst[6], const uint8_t src[6],
                       const uint8_t bssid[6], uint16_t seq, uint16_t algo,
                       uint16_t auth_seq, uint16_t status) {
    if (subtype == WIFI_MGMT_DEAUTH) return 0;
    uint8_t body[6];
    size_t n = auth_body(body, sizeof body, algo, auth_seq, status);
    if (!n) return 0;
    return wifi_frame_build(buf, cap, WIFI_FC_TYPE_MGMT, subtype, 0,
                            dst, src, bssid, seq, body, n);
}

size_t wifi_frame_deauth(uint8_t *buf, size_t cap, const uint8_t dst[6],
                         const uint8_t src[6], const uint8_t bssid[6],
                         uint16_t seq, uint16_t reason) {
    if (cap < 2) return 0;
    uint8_t body[2];
    wr16le(body, reason);
    return wifi_frame_build(buf, cap, WIFI_FC_TYPE_MGMT, WIFI_MGMT_DEAUTH, 0,
                            dst, src, bssid, seq, body, sizeof body);
}

size_t wifi_frame_assoc_req(uint8_t *buf, size_t cap, const uint8_t dst[6],
                            const uint8_t src[6], const uint8_t bssid[6],
                            const char *ssid, uint16_t seq) {
    uint8_t body[WIFI_80211_BODY];
    if (cap < 4) return 0;
    wr16le(body, 0x0411);               /* capability */
    wr16le(body + 2, 10);               /* listen interval */
    size_t o = 4;
    size_t slen = ssid ? strlen(ssid) : 0;
    if (slen > WIFI_80211_SSID_MAX - 1) slen = WIFI_80211_SSID_MAX - 1;
    o = append_ie(body, sizeof body, o, WIFI_IE_SSID,
                  (const uint8_t *)(ssid ? ssid : ""), slen);
    if (!o || o + sizeof rates_ie > sizeof body) return 0;
    memcpy(body + o, rates_ie, sizeof rates_ie);
    o += sizeof rates_ie;
    return wifi_frame_build(buf, cap, WIFI_FC_TYPE_MGMT, WIFI_MGMT_ASSOC_REQ, 0,
                            dst, src, bssid, seq, body, o);
}

size_t wifi_frame_assoc_resp(uint8_t *buf, size_t cap, const uint8_t dst[6],
                             const uint8_t src[6], const uint8_t bssid[6],
                             uint16_t seq, uint16_t status, uint16_t aid) {
    uint8_t body[WIFI_80211_BODY];
    if (cap < 6) return 0;
    wr16le(body, 0x0411);
    wr16le(body + 2, status);
    wr16le(body + 4, aid);
    size_t o = 6;
    if (o + sizeof rates_ie > sizeof body) return 0;
    memcpy(body + o, rates_ie, sizeof rates_ie);
    o += sizeof rates_ie;
    return wifi_frame_build(buf, cap, WIFI_FC_TYPE_MGMT, WIFI_MGMT_ASSOC_RESP, 0,
                            dst, src, bssid, seq, body, o);
}

size_t wifi_frame_data(uint8_t *buf, size_t cap, const uint8_t dst[6],
                       const uint8_t src[6], const uint8_t bssid[6],
                       uint16_t seq, uint16_t ethertype,
                       const void *payload, size_t len) {
    uint8_t body[WIFI_80211_BODY];
    if (len > sizeof body - 8) return 0;
    static const uint8_t snap[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };
    memcpy(body, snap, sizeof snap);
    body[6] = (uint8_t)(ethertype >> 8);
    body[7] = (uint8_t)ethertype;
    if (len) memcpy(body + 8, payload, len);
    return wifi_frame_build(buf, cap, WIFI_FC_TYPE_DATA, 0, 0,
                            dst, src, bssid, seq, body, len + 8);
}

bool wifi_frame_selftest(void) {
    uint8_t frame[WIFI_80211_MAX];
    uint8_t data[WIFI_80211_MAX];
    const uint8_t bssid[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    const uint8_t local[6] = { 0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE };
    wifi_frame_t f;
    bool ok = true;

    size_t n = wifi_frame_beacon(frame, sizeof frame, bssid, "Spiral-Lab", 1, true, 7);
    if (!n || n < WIFI_80211_HDR + WIFI_80211_FCS ||
        !wifi_frame_parse(frame, n, &f))
        ok = false;
    if (ok && (f.type != WIFI_FC_TYPE_MGMT || f.subtype != WIFI_MGMT_BEACON ||
               f.seq != 7))
        ok = false;
    char ssid[WIFI_80211_SSID_MAX];
    uint8_t channel = 0;
    const uint8_t *ies = NULL;
    size_t ies_len = 0;
    if (ok && (!wifi_frame_ies(&f, &ies, &ies_len) ||
               !wifi_ie_ssid(ies, ies_len, ssid, sizeof ssid) ||
               strcmp(ssid, "Spiral-Lab") ||
               !wifi_ie_channel(ies, ies_len, &channel) || channel != 1 ||
               !wifi_ie_has_rsn(ies, ies_len)))
        ok = false;

    if (n) {
        frame[30] ^= 0x40;
        if (wifi_frame_parse(frame, n, &f)) ok = false;
        frame[30] ^= 0x40;
    }
    if (wifi_frame_parse(frame, 23, &f)) ok = false;

    n = wifi_frame_probe_req(data, sizeof data, local, "Spiral-Lab", 3);
    if (!n || !wifi_frame_parse(data, n, &f) ||
        f.subtype != WIFI_MGMT_PROBE_REQ || f.seq != 3 ||
        !wifi_frame_ies(&f, &ies, &ies_len) ||
        !wifi_ie_ssid(ies, ies_len, ssid, sizeof ssid) ||
        strcmp(ssid, "Spiral-Lab"))
        ok = false;

    n = wifi_frame_auth(data, sizeof data, WIFI_MGMT_AUTH, bssid, local, bssid,
                        4, 0, 1, 0);
    if (!n || !wifi_frame_parse(data, n, &f) || f.subtype != WIFI_MGMT_AUTH ||
        f.body_len != 6 || f.body[0] != 0 || f.body[1] != 0 ||
        f.body[2] != 1 || f.body[3] != 0)
        ok = false;

    n = wifi_frame_deauth(data, sizeof data, bssid, local, bssid, 7, 3);
    if (!n || !wifi_frame_parse(data, n, &f) || f.subtype != WIFI_MGMT_DEAUTH ||
        f.body_len != 2 || f.body[0] != 3 || f.body[1] != 0 || f.seq != 7)
        ok = false;

    n = wifi_frame_assoc_req(data, sizeof data, bssid, local, bssid,
                             "Spiral-Lab", 5);
    if (!n || !wifi_frame_parse(data, n, &f) ||
        f.subtype != WIFI_MGMT_ASSOC_REQ ||
        !wifi_frame_ies(&f, &ies, &ies_len) ||
        !wifi_ie_ssid(ies, ies_len, ssid, sizeof ssid) ||
        strcmp(ssid, "Spiral-Lab"))
        ok = false;

    n = wifi_frame_data(data, sizeof data, bssid, local, bssid, 6,
                        WIFI_ETH_IPV6, "ipv6-test", 9);
    if (!n || !wifi_frame_parse(data, n, &f) || f.type != WIFI_FC_TYPE_DATA ||
        f.seq != 6 || f.body_len != 8 + 9 ||
        f.body[0] != 0xAA || f.body[1] != 0xAA || f.body[2] != 0x03 ||
        f.body[6] != 0x86 || f.body[7] != 0xDD ||
        memcmp(f.body + 8, "ipv6-test", 9))
        ok = false;

    const uint8_t bad_ie[] = { WIFI_IE_SSID, 9, 'x' };
    if (wifi_ie_find(bad_ie, sizeof bad_ie, WIFI_IE_SSID, NULL, NULL)) ok = false;

    return ok;
}
