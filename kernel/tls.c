/* Spiral - TLS 1.3 / TLS 1.2 client
 *
 * A real client implementation, not a wrapper: records, the TLS 1.3 key
 * schedule, the TLS 1.2 PRF, ECDHE over x25519, AEAD record protection, and
 * full certificate path validation through x509.c.
 *
 * Design rules:
 *   - No unauthenticated connection is ever returned to the caller.  The
 *     handshake either completes with a verified chain, a verified
 *     CertificateVerify / ServerKeyExchange signature and a verified
 *     Finished, or tls_connect() returns NULL with a reason.
 *   - No CBC, no RC4, no static RSA, no compression, no renegotiation.
 *   - Every length read from the wire is bounds checked before use.
 */
#include "tls.h"
#include "crypto.h"

/* Implemented in x509.c (declared here to keep the public header small). */
int x509_verify_chain(const uint8_t *const *ders, const size_t *lens, int count,
                      const char *hostname, char *err, size_t errcap);
int x509_public_verify(const uint8_t *cert, size_t certlen, int scheme,
                       const uint8_t *hash, size_t hashlen,
                       const uint8_t *sig, size_t siglen);

#define CT_CCS        20
#define CT_ALERT      21
#define CT_HANDSHAKE  22
#define CT_APPDATA    23

#define HS_CLIENT_HELLO        1
#define HS_SERVER_HELLO        2
#define HS_NEW_SESSION_TICKET  4
#define HS_ENCRYPTED_EXT       8
#define HS_CERTIFICATE        11
#define HS_SERVER_KEY_EXCH    12
#define HS_CERT_REQUEST       13
#define HS_SERVER_HELLO_DONE  14
#define HS_CERT_VERIFY        15
#define HS_CLIENT_KEY_EXCH    16
#define HS_FINISHED           20
#define HS_KEY_UPDATE         24

#define SUITE_AES128   0x1301
#define SUITE_AES256   0x1302
#define SUITE_CHACHA   0x1303
#define SUITE_ECDHE_RSA_AES128   0xc02f
#define SUITE_ECDHE_RSA_AES256   0xc030
#define SUITE_ECDHE_RSA_CHACHA   0xcca8
#define SUITE_ECDHE_ECDSA_AES128 0xc02b
#define SUITE_ECDHE_ECDSA_AES256 0xc02c
#define SUITE_ECDHE_ECDSA_CHACHA 0xcca9

#define HS_BUF (96 * 1024)
#define CERT_BUF (64 * 1024)
#define MAX_CERTS 8

struct tls_conn {
    tls_io      io;
    char        host[128];
    uint16_t    version;
    uint16_t    suite;
    bool        tls12;
    bool        is_384;
    bool        authenticated;
    bool        closed;
    bool        close_sent;
    char        err[80];
    char        proto[12];
    char        cipher_name[32];

    sha256_ctx  th256;
    sha512_ctx  th384;

    uint8_t     send_key[32], recv_key[32];
    uint8_t     send_iv[12], recv_iv[12];
    uint8_t     send_fixed[4], recv_fixed[4];
    int         key_len;
    bool        send_enc, recv_enc;
    uint64_t    send_seq, recv_seq;

    uint8_t     early[48], hs_secret[48], master[48];
    uint8_t     c_hs[48], s_hs[48], c_ap[48], s_ap[48];

    uint8_t    *rec;
    uint8_t    *txbuf;
    uint8_t    *plain;
    size_t      plain_len, plain_off;
    uint8_t    *hs;
    size_t      hs_len, hs_off;
    uint8_t    *cert;
    size_t      cert_used;

    uint8_t     client_random[32], server_random[32];
    uint8_t     session_id[32];
    int         session_id_len;
    uint8_t     priv[32], pub[32];
    uint8_t     peer_pub[32];
    int         group;

    const uint8_t *certs[MAX_CERTS];
    size_t      cert_lens[MAX_CERTS];
    int         ncert;
    int         hash_len;
};

/* --------------------------------------------------------------- utility */

static void tls_fail(tls_conn *t, const char *msg) {
    strncpy(t->err, msg, sizeof t->err - 1);
    t->err[sizeof t->err - 1] = 0;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t rd24(const uint8_t *p) {
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr24(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 16); p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)v;
}

static bool is_tls13_suite(uint16_t s) {
    return s == SUITE_AES128 || s == SUITE_AES256 || s == SUITE_CHACHA;
}

static bool suite_aes256(uint16_t s) {
    return s == SUITE_AES256 || s == SUITE_ECDHE_RSA_AES256 || s == SUITE_ECDHE_ECDSA_AES256;
}

static bool suite_chacha(uint16_t s) {
    return s == SUITE_CHACHA || s == SUITE_ECDHE_RSA_CHACHA || s == SUITE_ECDHE_ECDSA_CHACHA;
}

static int key_len_for(uint16_t s) {
    return (s == SUITE_AES128 || s == SUITE_ECDHE_RSA_AES128 ||
            s == SUITE_ECDHE_ECDSA_AES128) ? 16 : 32;
}

static bool is_384_for(uint16_t s) { return suite_aes256(s); }

static const char *cipher_name_for(uint16_t s) {
    switch (s) {
    case SUITE_AES128: return "TLS_AES_128_GCM_SHA256";
    case SUITE_AES256: return "TLS_AES_256_GCM_SHA384";
    case SUITE_CHACHA: return "TLS_CHACHA20_POLY1305_SHA256";
    case SUITE_ECDHE_RSA_AES128: return "ECDHE-RSA-AES128-GCM-SHA256";
    case SUITE_ECDHE_RSA_AES256: return "ECDHE-RSA-AES256-GCM-SHA384";
    case SUITE_ECDHE_RSA_CHACHA: return "ECDHE-RSA-CHACHA20-POLY1305";
    case SUITE_ECDHE_ECDSA_AES128: return "ECDHE-ECDSA-AES128-GCM-SHA256";
    case SUITE_ECDHE_ECDSA_AES256: return "ECDHE-ECDSA-AES256-GCM-SHA384";
    case SUITE_ECDHE_ECDSA_CHACHA: return "ECDHE-ECDSA-CHACHA20-POLY1305";
    default: return "unknown";
    }
}

static bool suite_offered(uint16_t s) {
    switch (s) {
    case SUITE_AES128: case SUITE_AES256: case SUITE_CHACHA:
    case SUITE_ECDHE_RSA_AES128: case SUITE_ECDHE_RSA_AES256:
    case SUITE_ECDHE_RSA_CHACHA:
    case SUITE_ECDHE_ECDSA_AES128: case SUITE_ECDHE_ECDSA_AES256:
    case SUITE_ECDHE_ECDSA_CHACHA:
        return true;
    default:
        return false;
    }
}

/* --------------------------------------------------------------- hashing */

static void th_update(tls_conn *t, const void *data, size_t len) {
    sha256_update(&t->th256, data, len);
    sha384_update(&t->th384, data, len);
}

static void th_hash(const tls_conn *t, uint8_t *out, size_t *len) {
    if (t->is_384) {
        sha512_ctx c = t->th384;
        sha384_final(&c, out);
        *len = 48;
    } else {
        sha256_ctx c = t->th256;
        sha256_final(&c, out);
        *len = 32;
    }
}

static void hash_bytes(bool is384, const void *data, size_t len, uint8_t *out, size_t *outlen) {
    if (is384) { sha384(data, len, out); *outlen = 48; }
    else { sha256(data, len, out); *outlen = 32; }
}

/* ---------------------------------------------------------------- HKDF */

static void hmac_hash(bool is384, const uint8_t *key, size_t keylen,
                      const void *msg, size_t msglen, uint8_t *out) {
    if (is384) hmac_sha384(key, keylen, msg, msglen, out);
    else hmac_sha256(key, keylen, msg, msglen, out);
}

static void hkdf_extract(bool is384, const uint8_t *salt, size_t saltlen,
                         const uint8_t *ikm, size_t ikmlen, uint8_t *prk) {
    static const uint8_t zero[48] = { 0 };
    if (!salt || !saltlen) { salt = zero; saltlen = is384 ? 48 : 32; }
    hmac_hash(is384, salt, saltlen, ikm, ikmlen, prk);
}

static void hkdf_expand(bool is384, const uint8_t *prk, const uint8_t *info,
                        size_t infolen, uint8_t *out, size_t outlen) {
    uint8_t t[48];
    uint8_t msg[48 + 512 + 1];
    size_t hlen = is384 ? 48 : 32;
    size_t tlen = 0, done = 0;
    uint8_t ctr = 1;
    while (done < outlen) {
        size_t n = 0;
        if (tlen) { memcpy(msg, t, tlen); n = tlen; }
        if (infolen > 512) return;
        memcpy(msg + n, info, infolen);
        n += infolen;
        msg[n++] = ctr++;
        hmac_hash(is384, prk, hlen, msg, n, t);
        tlen = hlen;
        size_t take = outlen - done;
        if (take > tlen) take = tlen;
        memcpy(out + done, t, take);
        done += take;
    }
}

/* HKDF-Expand-Label: the context is always a transcript hash (or empty). */
static void expand_label(const tls_conn *t, const uint8_t *secret, const char *label,
                         const uint8_t *ctx, size_t ctxlen, uint8_t *out, size_t outlen) {
    uint8_t info[2 + 1 + 7 + 16 + 1 + 48];
    size_t ll = strlen(label);
    size_t n = 0;
    info[n++] = (uint8_t)(outlen >> 8);
    info[n++] = (uint8_t)outlen;
    info[n++] = (uint8_t)(ll + 6);
    memcpy(info + n, "tls13 ", 6); n += 6;
    memcpy(info + n, label, ll); n += ll;
    info[n++] = (uint8_t)ctxlen;
    if (ctxlen) { memcpy(info + n, ctx, ctxlen); n += ctxlen; }
    hkdf_expand(t->is_384, secret, info, n, out, outlen);
}

/* Derive-Secret(secret, label, transcript-hash) */
static void derive_secret(const tls_conn *t, const uint8_t *secret, const char *label,
                          const uint8_t *hash, size_t hashlen, uint8_t *out) {
    expand_label(t, secret, label, hash, hashlen, out, (size_t)t->hash_len);
}

/* ------------------------------------------------------------- record I/O */

static int io_write_all(tls_conn *t, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len) {
        int n = t->io.send(t->io.ctx, p, len);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int io_read_exact(tls_conn *t, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len) {
        long n = t->io.recv(t->io.ctx, p, len, 20000);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static void make_nonce(const uint8_t iv[12], uint64_t seq, uint8_t nonce[12]) {
    memcpy(nonce, iv, 12);
    for (int i = 0; i < 8; i++) nonce[11 - i] ^= (uint8_t)(seq >> (8 * i));
}

static bool aead_encrypt(tls_conn *t, const uint8_t *nonce, const uint8_t *aad,
                         size_t aadlen, const uint8_t *in, size_t len,
                         uint8_t *out, uint8_t tag[16]) {
    if (suite_chacha(t->suite)) {
        chacha20_poly1305_encrypt(t->send_key, nonce, aad, aadlen, in, len, out, tag);
        return true;
    }
    if (suite_aes256(t->suite)) {
        aes256_gcm_encrypt(t->send_key, nonce, 12, aad, aadlen, in, len, out, tag);
        return true;
    }
    aes128_gcm_encrypt(t->send_key, nonce, 12, aad, aadlen, in, len, out, tag);
    return true;
}

static bool aead_decrypt(tls_conn *t, const uint8_t *nonce, const uint8_t *aad,
                         size_t aadlen, const uint8_t *in, size_t len,
                         uint8_t *out, const uint8_t tag[16]) {
    if (suite_chacha(t->suite))
        return chacha20_poly1305_decrypt(t->recv_key, nonce, aad, aadlen, in, len, out, tag);
    if (suite_aes256(t->suite))
        return aes256_gcm_decrypt(t->recv_key, nonce, 12, aad, aadlen, in, len, out, tag);
    return aes128_gcm_decrypt(t->recv_key, nonce, 12, aad, aadlen, in, len, out, tag);
}

static int send_record(tls_conn *t, uint8_t type, const void *data, size_t len) {
    const uint8_t *in = data;
    while (len) {
        size_t chunk = len > TLS_PLAIN_MAX ? TLS_PLAIN_MAX : len;
        uint8_t hdr[5];
        /* TLS 1.3 encrypts with the inner content type and an outer record
         * type of application_data; TLS 1.2 keeps the real record type. */
        hdr[0] = (t->send_enc && !t->tls12) ? CT_APPDATA : type;
        hdr[1] = 0x03;
        hdr[2] = 0x03;

        if (t->send_enc && !t->tls12) {
            /* TLS 1.3: inner plaintext = content || type. */
            uint8_t *inner = t->txbuf;
            memcpy(inner, in, chunk);
            inner[chunk] = type;
            size_t frag = chunk + 1 + 16;
            wr16(hdr + 3, (uint16_t)frag);
            uint8_t nonce[12];
            make_nonce(t->send_iv, t->send_seq, nonce);
            uint8_t *ct = t->rec;
            uint8_t tag[16];
            aead_encrypt(t, nonce, hdr, 5, inner, chunk + 1, ct, tag);
            if (io_write_all(t, hdr, 5) < 0) return -1;
            if (io_write_all(t, ct, chunk + 1) < 0) return -1;
            if (io_write_all(t, tag, 16) < 0) return -1;
            t->send_seq++;
        } else if (t->send_enc && t->tls12) {
            /* TLS 1.2 AEAD: explicit nonce is the sequence number. */
            uint8_t nonce[12];
            memcpy(nonce, t->send_fixed, 4);
            for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)(t->send_seq >> (8 * (7 - i)));
            uint8_t aad[13];
            for (int i = 0; i < 8; i++) aad[i] = (uint8_t)(t->send_seq >> (8 * (7 - i)));
            aad[8] = type;
            aad[9] = 0x03;
            aad[10] = 0x03;
            wr16(aad + 11, (uint16_t)chunk);
            size_t frag = 8 + chunk + 16;
            wr16(hdr + 3, (uint16_t)frag);
            uint8_t tag[16];
            aead_encrypt(t, nonce, aad, sizeof aad, in, chunk, t->rec + 8, tag);
            memcpy(t->rec, nonce + 4, 8);
            memcpy(t->rec + 8 + chunk, tag, 16);
            if (io_write_all(t, hdr, 5) < 0) return -1;
            if (io_write_all(t, t->rec, frag) < 0) return -1;
            t->send_seq++;
        } else {
            wr16(hdr + 3, (uint16_t)chunk);
            if (io_write_all(t, hdr, 5) < 0) return -1;
            if (io_write_all(t, in, chunk) < 0) return -1;
        }
        in += chunk;
        len -= chunk;
    }
    return 0;
}

/* Read one record.  Returns 0 and the content type plus plaintext; -1 on a
 * transport error, a protocol violation or an authentication failure. */
static int read_record(tls_conn *t, uint8_t *type, uint8_t *out, size_t cap, size_t *outlen) {
    uint8_t hdr[5];
    if (io_read_exact(t, hdr, 5) < 0) return -1;
    uint8_t ct = hdr[0];
    uint16_t ver = rd16(hdr + 1);
    size_t len = rd16(hdr + 3);
    if (ver < 0x0301 || ver > 0x0304) return -1;
    if (len == 0 || len > TLS_RECORD_MAX) return -1;
    if (io_read_exact(t, t->rec, len) < 0) return -1;

    if (t->recv_enc && (t->tls12 ? ct != CT_CCS : ct == CT_APPDATA)) {
        if (ct == CT_CCS) return -1;
        size_t inner_len;
        uint8_t nonce[12];
        if (!t->tls12) {
            if (ct != CT_APPDATA || len < 17) return -1;
            make_nonce(t->recv_iv, t->recv_seq, nonce);
            inner_len = len - 16;
            if (inner_len > cap) return -1;
            if (!aead_decrypt(t, nonce, hdr, 5, t->rec, inner_len, out, t->rec + inner_len))
                return -1;
            /* Strip zero padding; the last non-zero byte is the real type. */
            size_t end = inner_len;
            while (end > 0 && out[end - 1] == 0) end--;
            if (end == 0) return -1;
            *type = out[end - 1];
            *outlen = end - 1;
        } else {
            if (len < 8 + 16 + 1) return -1;
            uint8_t explicit_nonce[8];
            memcpy(explicit_nonce, t->rec, 8);
            memcpy(nonce, t->recv_fixed, 4);
            memcpy(nonce + 4, explicit_nonce, 8);
            uint8_t aad[13];
            for (int i = 0; i < 8; i++) aad[i] = (uint8_t)(t->recv_seq >> (8 * (7 - i)));
            aad[8] = ct;
            aad[9] = 0x03;
            aad[10] = 0x03;
            size_t plain = len - 8 - 16;
            wr16(aad + 11, (uint16_t)plain);
            if (plain > cap) return -1;
            if (!aead_decrypt(t, nonce, aad, sizeof aad, t->rec + 8, plain, out,
                              t->rec + 8 + plain))
                return -1;
            *type = ct;
            *outlen = plain;
            /* An encrypted alert is still an alert. */
        }
        t->recv_seq++;
        return 0;
    }

    if (!t->tls12 && t->recv_enc && ct != CT_CCS) return -1;
    if (len > cap) return -1;
    memcpy(out, t->rec, len);
    *type = ct;
    *outlen = len;
    return 0;
}

/* ---------------------------------------------------------- handshake queue */

typedef struct {
    uint8_t *raw;
    size_t   rawlen;
    uint8_t  htype;
    uint8_t *body;
    size_t   len;
} hs_msg;

static int hs_peek(tls_conn *t, hs_msg *m) {
    for (;;) {
        if (t->hs_len - t->hs_off >= 4) {
            uint8_t *h = t->hs + t->hs_off;
            size_t mlen = rd24(h + 1);
            if (mlen > HS_BUF - 4) return -1;
            if (t->hs_len - t->hs_off >= 4 + mlen) {
                m->raw = h;
                m->rawlen = 4 + mlen;
                m->htype = h[0];
                m->body = h + 4;
                m->len = mlen;
                return 0;
            }
        }
        if (t->hs_off) {
            memmove(t->hs, t->hs + t->hs_off, t->hs_len - t->hs_off);
            t->hs_len -= t->hs_off;
            t->hs_off = 0;
        }
        if (t->hs_len >= HS_BUF - 1) return -1;
        uint8_t type;
        size_t n = 0;
        if (read_record(t, &type, t->hs + t->hs_len, HS_BUF - t->hs_len, &n) < 0) return -1;
        if (type == CT_CCS) {
            if (t->tls12 && !t->recv_enc) { t->recv_enc = true; t->recv_seq = 0; }
            continue;
        }
        if (type == CT_ALERT) {
            if (n >= 2 && t->hs[t->hs_len + 1] == 0) tls_fail(t, "closed by server");
            else tls_fail(t, "server sent a fatal alert");
            return -1;
        }
        if (type != CT_HANDSHAKE) return -1;
        t->hs_len += n;
    }
}

static void hs_consume(tls_conn *t, const hs_msg *m) {
    th_update(t, m->raw, m->rawlen);
    t->hs_off += m->rawlen;
}

static int hs_send(tls_conn *t, uint8_t type, const uint8_t *body, size_t len) {
    uint8_t buf[1024];
    if (len + 4 > sizeof buf) return -1;
    buf[0] = type;
    wr24(buf + 1, (uint32_t)len);
    memcpy(buf + 4, body, len);
    th_update(t, buf, len + 4);
    return send_record(t, CT_HANDSHAKE, buf, len + 4);
}

/* --------------------------------------------------------- ClientHello */

typedef struct {
    uint8_t *p;
    size_t   n, cap;
    bool     ok;
} wbuf;

static void wb_init(wbuf *w, uint8_t *p, size_t cap) { w->p = p; w->n = 0; w->cap = cap; w->ok = true; }
static void wb_u8(wbuf *w, uint8_t v) {
    if (w->n + 1 > w->cap) { w->ok = false; return; }
    w->p[w->n++] = v;
}
static void wb_u16(wbuf *w, uint16_t v) {
    if (w->n + 2 > w->cap) { w->ok = false; return; }
    w->p[w->n++] = (uint8_t)(v >> 8);
    w->p[w->n++] = (uint8_t)v;
}
static void wb_bytes(wbuf *w, const void *p, size_t n) {
    if (w->n + n > w->cap) { w->ok = false; return; }
    memcpy(w->p + w->n, p, n);
    w->n += n;
}
static void wb_patch16(wbuf *w, size_t at, size_t value) {
    wr16(w->p + at, (uint16_t)value);
}

static void ext_begin(wbuf *w, uint16_t type, size_t *len_at) {
    wb_u16(w, type);
    *len_at = w->n;
    wb_u16(w, 0);
}
static void ext_end(wbuf *w, size_t len_at) {
    wb_patch16(w, len_at, w->n - len_at - 2);
}

static int build_client_hello(tls_conn *t, uint8_t *out, size_t cap) {
    static const uint16_t suites[] = {
        SUITE_AES128, SUITE_CHACHA, SUITE_AES256,
        SUITE_ECDHE_RSA_AES128, SUITE_ECDHE_ECDSA_AES128,
        SUITE_ECDHE_RSA_CHACHA, SUITE_ECDHE_ECDSA_CHACHA,
        SUITE_ECDHE_RSA_AES256, SUITE_ECDHE_ECDSA_AES256,
    };
    static const uint16_t sigalgs[] = {
        0x0403, 0x0804, 0x0401, 0x0503, 0x0805, 0x0501,
    };
    wbuf w;
    wb_init(&w, out, cap);
    wb_u16(&w, 0x0303);
    wb_bytes(&w, t->client_random, 32);
    wb_u8(&w, (uint8_t)t->session_id_len);
    wb_bytes(&w, t->session_id, (size_t)t->session_id_len);
    wb_u16(&w, (uint16_t)(sizeof suites));
    for (size_t i = 0; i < ARRAY_LEN(suites); i++) wb_u16(&w, suites[i]);
    wb_u8(&w, 1);
    wb_u8(&w, 0);
    size_t ext_len_at = w.n;
    wb_u16(&w, 0);
    size_t ext_start = w.n;

    /* server_name */
    size_t e;
    ext_begin(&w, 0x0000, &e);
    {
        size_t list_at = w.n;
        wb_u16(&w, 0);
        wb_u8(&w, 0);
        wb_u16(&w, (uint16_t)strlen(t->host));
        wb_bytes(&w, t->host, strlen(t->host));
        wb_patch16(&w, list_at, w.n - list_at - 2);
    }
    ext_end(&w, e);

    /* supported_groups: x25519, secp256r1 */
    ext_begin(&w, 0x000a, &e);
    {
        size_t l = w.n;
        wb_u16(&w, 0);
        wb_u16(&w, 0x001d);
        wb_u16(&w, 0x0017);
        wb_patch16(&w, l, w.n - l - 2);
    }
    ext_end(&w, e);

    /* signature_algorithms */
    ext_begin(&w, 0x000d, &e);
    {
        size_t l = w.n;
        wb_u16(&w, 0);
        for (size_t i = 0; i < ARRAY_LEN(sigalgs); i++) wb_u16(&w, sigalgs[i]);
        wb_patch16(&w, l, w.n - l - 2);
    }
    ext_end(&w, e);

    /* supported_versions: TLS 1.3 and 1.2 */
    ext_begin(&w, 0x002b, &e);
    wb_u8(&w, 4);
    wb_u16(&w, 0x0304);
    wb_u16(&w, 0x0303);
    ext_end(&w, e);

    /* key_share: one x25519 share */
    ext_begin(&w, 0x0033, &e);
    {
        size_t l = w.n;
        wb_u16(&w, 0);
        wb_u16(&w, 0x001d);
        wb_u16(&w, 32);
        wb_bytes(&w, t->pub, 32);
        wb_patch16(&w, l, w.n - l - 2);
    }
    ext_end(&w, e);

    /* ALPN: http/1.1 */
    ext_begin(&w, 0x0010, &e);
    {
        size_t l = w.n;
        wb_u16(&w, 0);
        wb_u8(&w, 8);
        wb_bytes(&w, "http/1.1", 8);
        wb_patch16(&w, l, w.n - l - 2);
    }
    ext_end(&w, e);

    /* ec_point_formats: uncompressed */
    ext_begin(&w, 0x000b, &e);
    wb_u8(&w, 1);
    wb_u8(&w, 0);
    ext_end(&w, e);

    wb_patch16(&w, ext_len_at, w.n - ext_start);
    return w.ok ? (int)w.n : -1;
}

/* --------------------------------------------------------- ServerHello */

static bool hrr_random(const uint8_t *r) {
    static const uint8_t magic[32] = {
        0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11, 0xbe, 0x1d, 0x8c, 0x02,
        0x1e, 0x65, 0xb8, 0x91, 0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb, 0x8c, 0x5e,
        0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c,
    };
    return !memcmp(r, magic, 32);
}

static int parse_server_hello(tls_conn *t, const hs_msg *m) {
    const uint8_t *p = m->body;
    size_t n = m->len;
    if (n < 38) return -1;
    uint16_t legacy = rd16(p);
    if (legacy != 0x0303) return -1;
    memcpy(t->server_random, p + 2, 32);
    if (hrr_random(t->server_random)) {
        tls_fail(t, "server requested a HelloRetryRequest (unsupported group)");
        return -1;
    }
    size_t sidlen = p[34];
    if (34 + 1 + sidlen + 3 > n) return -1;
    const uint8_t *sid = p + 35;
    const uint8_t *q = p + 35 + sidlen;
    uint16_t suite = rd16(q);
    if (!suite_offered(suite)) {
        tls_fail(t, "server selected a cipher suite that was not offered");
        return -1;
    }
    if (q[2] != 0) return -1;
    t->suite = suite;
    t->is_384 = is_384_for(suite);
    t->hash_len = t->is_384 ? 48 : 32;
    t->key_len = key_len_for(suite);
    strncpy(t->cipher_name, cipher_name_for(suite), sizeof t->cipher_name - 1);
    q += 3;
    if (q + 2 > p + n) return -1;
    size_t ext_total = rd16(q);
    q += 2;
    if (q + ext_total > p + n) return -1;

    uint16_t supported_version = 0;
    bool have_key_share = false;
    uint16_t group = 0;
    const uint8_t *peer = NULL;
    size_t peer_len = 0;

    const uint8_t *e = q;
    const uint8_t *eend = q + ext_total;
    while (e + 4 <= eend) {
        uint16_t type = rd16(e);
        uint16_t len = rd16(e + 2);
        const uint8_t *v = e + 4;
        if (v + len > eend) return -1;
        if (type == 0x002b) {
            if (len != 2) return -1;
            supported_version = rd16(v);
        } else if (type == 0x0033) {
            if (len < 4) return -1;
            group = rd16(v);
            size_t kl = rd16(v + 2);
            if (kl + 4 != len) return -1;
            peer = v + 4;
            peer_len = kl;
            have_key_share = true;
        } else if (type == 0xff01) {
            if (len < 1 || v[0] != 0) {
                tls_fail(t, "server requested renegotiation");
                return -1;
            }
        } else if (type == 0x0017) {
            tls_fail(t, "server negotiated extended master secret without support");
            return -1;
        } else if (type == 0x002a) {
            tls_fail(t, "server sent a pre-shared key extension we did not offer");
            return -1;
        }
        e = v + len;
    }

    if (supported_version == 0x0304) {
        /* TLS 1.3 requires the legacy_session_id echo to match exactly. */
        if ((int)sidlen != t->session_id_len || memcmp(sid, t->session_id, sidlen))
            return -1;
        t->version = 0x0304;
        t->tls12 = false;
        strcpy(t->proto, "TLS 1.3");
        if (!have_key_share || group != 0x001d || peer_len != 32) {
            tls_fail(t, "server key share is not x25519");
            return -1;
        }
    } else if (supported_version == 0 || supported_version == 0x0303) {
        t->version = 0x0303;
        t->tls12 = true;
        strcpy(t->proto, "TLS 1.2");
        /* Downgrade sentinel (RFC 8446 4.1.3): a TLS 1.2 server that saw a
         * 1.3-capable client Hello must not send this random. */
        static const uint8_t sentinel[8] = { 'D', 'O', 'W', 'N', 'G', 'R', 'D', 1 };
        if (!memcmp(t->server_random + 24, sentinel, 8)) {
            tls_fail(t, "server signalled a downgrade");
            return -1;
        }
        if (is_tls13_suite(t->suite)) {
            tls_fail(t, "server selected a TLS 1.3 suite for TLS 1.2");
            return -1;
        }
    } else {
        tls_fail(t, "server selected an unsupported protocol version");
        return -1;
    }
    t->group = 0x001d;
    if (!have_key_share) {
        if (!t->tls12) return -1;
        return 0;                      /* key arrives in ServerKeyExchange */
    }
    if (peer_len != 32) return -1;
    memcpy(t->peer_pub, peer, 32);
    return 0;
}

/* -------------------------------------------------------- certificates */

static bool parse_cert_msg(tls_conn *t, const hs_msg *m) {
    if (m->len < 3 || m->len > CERT_BUF) return false;
    memcpy(t->cert, m->body, m->len);
    t->cert_used = m->len;
    const uint8_t *p = t->cert;
    size_t n = t->cert_used;
    size_t off;
    if (!t->tls12) {
        if (n < 1) return false;
        size_t ctx = p[0];
        if (1 + ctx + 3 > n) return false;
        size_t list = rd24(p + 1 + ctx);
        off = 1 + ctx + 3;
        if (off + list > n) return false;
        n = off + list;
    } else {
        size_t list = rd24(p);
        off = 3;
        if (off + list > n) return false;
        n = off + list;
    }
    int count = 0;
    while (off + 3 <= n && count < MAX_CERTS) {
        size_t clen = rd24(p + off);
        off += 3;
        if (!clen || off + clen > n) return false;
        t->certs[count] = p + off;
        t->cert_lens[count] = clen;
        off += clen;
        if (!t->tls12) {
            if (off + 2 > n) return false;
            size_t elen = rd16(p + off);
            off += 2;
            if (off + elen > n) return false;
            off += elen;
        }
        count++;
    }
    t->ncert = count;
    return count > 0;
}

static int verify_chain(tls_conn *t) {
    char err[96];
    err[0] = 0;
    if (x509_verify_chain(t->certs, t->cert_lens, t->ncert, t->host,
                          err, sizeof err) != 0) {
        tls_fail(t, err[0] ? err : "certificate chain verification failed");
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------- alerts */

static int read_alert(tls_conn *t, const uint8_t *body, size_t len) {
    if (len < 2) return -1;
    if (body[1] == 0) {                    /* close_notify */
        t->closed = true;
        return 1;
    }
    tls_fail(t, "server closed the connection with a fatal alert");
    return -1;
}

/* --------------------------------------------------------- TLS 1.3 */

static void install_traffic(tls_conn *t, const uint8_t *secret, bool recv) {
    uint8_t key[32], iv[12];
    expand_label(t, secret, "key", NULL, 0, key, (size_t)t->key_len);
    expand_label(t, secret, "iv", NULL, 0, iv, 12);
    if (recv) {
        memcpy(t->recv_key, key, (size_t)t->key_len);
        memcpy(t->recv_iv, iv, 12);
        t->recv_enc = true;
        t->recv_seq = 0;
    } else {
        memcpy(t->send_key, key, (size_t)t->key_len);
        memcpy(t->send_iv, iv, 12);
        t->send_enc = true;
        t->send_seq = 0;
    }
}

static void finished_mac(tls_conn *t, const uint8_t *traffic, const uint8_t *th,
                         size_t thlen, uint8_t *out) {
    uint8_t fkey[48];
    expand_label(t, traffic, "finished", NULL, 0, fkey, (size_t)t->hash_len);
    hmac_hash(t->is_384, fkey, (size_t)t->hash_len, th, thlen, out);
}

static int tls13_handshake(tls_conn *t, hs_msg *sh) {
    if (parse_server_hello(t, sh) < 0) return -1;
    th_update(t, sh->raw, sh->rawlen);
    t->hs_off += sh->rawlen;

    uint8_t shared[32];
    if (x25519(shared, t->priv, t->peer_pub) != 0) {
        tls_fail(t, "peer key share is not a valid x25519 point");
        return -1;
    }

    uint8_t zeros[48] = { 0 };
    uint8_t empty_hash[48], derived[48], th[48];
    size_t hl = (size_t)t->hash_len;
    hash_bytes(t->is_384, "", 0, empty_hash, &hl);

    hkdf_extract(t->is_384, NULL, 0, zeros, (size_t)t->hash_len, t->early);
    derive_secret(t, t->early, "derived", empty_hash, (size_t)t->hash_len, derived);
    hkdf_extract(t->is_384, derived, (size_t)t->hash_len, shared, 32, t->hs_secret);

    size_t thlen;
    th_hash(t, th, &thlen);
    derive_secret(t, t->hs_secret, "c hs traffic", th, thlen, t->c_hs);
    derive_secret(t, t->hs_secret, "s hs traffic", th, thlen, t->s_hs);

    install_traffic(t, t->s_hs, true);      /* server handshake traffic */
    install_traffic(t, t->c_hs, false);     /* client handshake traffic */

    /* EncryptedExtensions */
    hs_msg m;
    if (hs_peek(t, &m) < 0) return -1;
    if (m.htype != HS_ENCRYPTED_EXT) { tls_fail(t, "expected EncryptedExtensions"); return -1; }
    hs_consume(t, &m);

    /* Certificate */
    if (hs_peek(t, &m) < 0) return -1;
    if (m.htype == HS_CERT_REQUEST) {
        tls_fail(t, "server requested a client certificate, which Spiral cannot provide");
        return -1;
    }
    if (m.htype != HS_CERTIFICATE) { tls_fail(t, "expected Certificate"); return -1; }
    if (!parse_cert_msg(t, &m)) { tls_fail(t, "malformed Certificate message"); return -1; }
    hs_consume(t, &m);
    if (verify_chain(t) < 0) return -1;

    /* CertificateVerify */
    if (hs_peek(t, &m) < 0) return -1;
    if (m.htype != HS_CERT_VERIFY) { tls_fail(t, "expected CertificateVerify"); return -1; }
    {
        if (m.len < 4) return -1;
        uint16_t scheme = rd16(m.body);
        size_t siglen = rd16(m.body + 2);
        if (4 + siglen != m.len) return -1;
        static const char ctx[] = "TLS 1.3, server CertificateVerify";
        uint8_t data[64 + sizeof ctx + 48];
        memset(data, 0x20, 64);
        memcpy(data + 64, ctx, sizeof ctx);          /* includes the NUL */
        uint8_t sigth[48];
        size_t sigthlen = 0;
        th_hash(t, sigth, &sigthlen);
        memcpy(data + 64 + sizeof ctx, sigth, sigthlen);
        int hash_id = (scheme == 0x0501 || scheme == 0x0503 || scheme == 0x0805 ||
                       scheme == 0x0601 || scheme == 0x0806) ? 6 :
                      (scheme == 0x0603 ? 7 : 5);
        uint8_t dig[64];
        size_t diglen = 0;
        hash_bytes(hash_id == 6, data, 64 + sizeof ctx + sigthlen, dig, &diglen);
        if (x509_public_verify(t->certs[0], t->cert_lens[0], scheme, dig, diglen,
                               m.body + 4, siglen) != 0) {
            tls_fail(t, "server CertificateVerify signature is invalid");
            return -1;
        }
    }
    hs_consume(t, &m);

    /* Finished */
    if (hs_peek(t, &m) < 0) return -1;
    if (m.htype != HS_FINISHED) { tls_fail(t, "expected Finished"); return -1; }
    {
        uint8_t expect[48], th[48];
        size_t thlen;
        th_hash(t, th, &thlen);
        finished_mac(t, t->s_hs, th, thlen, expect);
        if (m.len != (size_t)t->hash_len || !crypto_equal(expect, m.body, (size_t)t->hash_len)) {
            tls_fail(t, "server Finished does not verify");
            return -1;
        }
    }
    hs_consume(t, &m);

    /* Application traffic secrets: transcript through server Finished. */
    uint8_t master_derived[48], master[48], app_th[48];
    derive_secret(t, t->hs_secret, "derived", empty_hash, (size_t)t->hash_len, master_derived);
    hkdf_extract(t->is_384, master_derived, (size_t)t->hash_len, zeros, (size_t)t->hash_len, master);
    memcpy(t->master, master, sizeof master);
    size_t athlen;
    th_hash(t, app_th, &athlen);
    derive_secret(t, master, "c ap traffic", app_th, athlen, t->c_ap);
    derive_secret(t, master, "s ap traffic", app_th, athlen, t->s_ap);
    install_traffic(t, t->s_ap, true);

    /* Client Finished with the handshake keys, then switch to app keys. */
    uint8_t cf[48], cf_th[48];
    size_t cflen;
    th_hash(t, cf_th, &cflen);
    finished_mac(t, t->c_hs, cf_th, cflen, cf);
    if (hs_send(t, HS_FINISHED, cf, (size_t)t->hash_len) < 0) {
        tls_fail(t, "could not send Finished");
        return -1;
    }
    install_traffic(t, t->c_ap, false);
    t->authenticated = true;
    return 0;
}

/* --------------------------------------------------------- TLS 1.2 */

static void p_hash(bool is384, const uint8_t *secret, size_t slen,
                   const uint8_t *seed, size_t seedlen, uint8_t *out, size_t outlen) {
    uint8_t a[48], b[48], msg[48 + 256];
    size_t hlen = is384 ? 48 : 32;
    hmac_hash(is384, secret, slen, seed, seedlen, a);
    size_t done = 0;
    while (done < outlen) {
        if (hlen + seedlen > sizeof msg) return;
        memcpy(msg, a, hlen);
        memcpy(msg + hlen, seed, seedlen);
        hmac_hash(is384, secret, slen, msg, hlen + seedlen, b);
        size_t take = outlen - done;
        if (take > hlen) take = hlen;
        memcpy(out + done, b, take);
        done += take;
        uint8_t next[48];
        hmac_hash(is384, secret, slen, a, hlen, next);
        memcpy(a, next, hlen);
    }
}

static void tls12_prf(tls_conn *t, const uint8_t *secret, size_t slen,
                      const char *label, const uint8_t *seed, size_t seedlen,
                      uint8_t *out, size_t outlen) {
    uint8_t full[48 + 256];
    size_t ll = strlen(label);
    if (ll + seedlen > sizeof full) return;
    memcpy(full, label, ll);
    memcpy(full + ll, seed, seedlen);
    p_hash(t->is_384, secret, slen, full, ll + seedlen, out, outlen);
}

static int tls12_handshake(tls_conn *t, hs_msg *sh) {
    if (parse_server_hello(t, sh) < 0) return -1;
    th_update(t, sh->raw, sh->rawlen);
    t->hs_off += sh->rawlen;

    hs_msg m;
    /* Certificate */
    if (hs_peek(t, &m) < 0) return -1;
    if (m.htype != HS_CERTIFICATE) { tls_fail(t, "expected Certificate"); return -1; }
    if (!parse_cert_msg(t, &m)) { tls_fail(t, "malformed Certificate message"); return -1; }
    hs_consume(t, &m);
    if (verify_chain(t) < 0) return -1;

    /* ServerKeyExchange */
    if (hs_peek(t, &m) < 0) return -1;
    if (m.htype != HS_SERVER_KEY_EXCH) { tls_fail(t, "expected ServerKeyExchange"); return -1; }
    {
        if (m.len < 8) return -1;
        uint8_t curve_type = m.body[0];
        uint16_t group = rd16(m.body + 1);
        size_t plen = m.body[3];
        if (curve_type != 3 || plen + 8 > m.len) {
            tls_fail(t, "server sent an ECDHE parameters message this client cannot use");
            return -1;
        }
        if (group != 0x001d || plen != 32) {
            tls_fail(t, "server chose an ECDHE group this client cannot use");
            return -1;
        }
        const uint8_t *peer = m.body + 4;
        size_t off = 4 + plen;
        uint8_t hash_alg = m.body[off];
        uint8_t sig_alg = m.body[off + 1];
        size_t siglen = rd16(m.body + off + 2);
        if (off + 4 + siglen != m.len) return -1;
        const uint8_t *sig = m.body + off + 4;
        int scheme = -1;
        if (hash_alg == 4 && sig_alg == 1) scheme = 0x0401;
        else if (hash_alg == 4 && sig_alg == 3) scheme = 0x0403;
        else if (hash_alg == 5 && sig_alg == 1) scheme = 0x0501;
        else if (hash_alg == 5 && sig_alg == 3) scheme = 0x0503;
        else if (hash_alg == 8 && sig_alg == 4) scheme = 0x0804;   /* RSA-PSS */
        else if (hash_alg == 8 && sig_alg == 5) scheme = 0x0805;
        if (scheme < 0) {
            tls_fail(t, "server used a signature algorithm this client does not accept");
            return -1;
        }
        uint8_t signed_data[32 + 32 + 128];
        memcpy(signed_data, t->client_random, 32);
        memcpy(signed_data + 32, t->server_random, 32);
        if (off > sizeof signed_data - 64) return -1;
        memcpy(signed_data + 64, m.body, off);
        size_t signed_len = 64 + off;
        uint8_t dig[64];
        size_t diglen = 0;
        bool use384 = scheme == 0x0501 || scheme == 0x0503 || scheme == 0x0805;
        hash_bytes(use384, signed_data, signed_len, dig, &diglen);
        if (x509_public_verify(t->certs[0], t->cert_lens[0], scheme, dig, diglen,
                               sig, siglen) != 0) {
            tls_fail(t, "server key exchange signature is invalid");
            return -1;
        }
        memcpy(t->peer_pub, peer, 32);
    }
    hs_consume(t, &m);

    /* ServerHelloDone */
    if (hs_peek(t, &m) < 0) return -1;
    if (m.htype != HS_SERVER_HELLO_DONE) { tls_fail(t, "expected ServerHelloDone"); return -1; }
    hs_consume(t, &m);

    /* ClientKeyExchange with our x25519 share. */
    uint8_t shared[32];
    if (x25519(shared, t->priv, t->peer_pub) != 0) {
        tls_fail(t, "server ECDHE share is not a valid x25519 point");
        return -1;
    }
    uint8_t cke[33];
    cke[0] = 32;
    memcpy(cke + 1, t->pub, 32);
    if (hs_send(t, HS_CLIENT_KEY_EXCH, cke, sizeof cke) < 0) return -1;

    /* Master secret and key block. */
    uint8_t seed[64];
    memcpy(seed, t->client_random, 32);
    memcpy(seed + 32, t->server_random, 32);
    tls12_prf(t, shared, 32, "master secret", seed, 64, t->master, 48);

    uint8_t keyseed[64];
    memcpy(keyseed, t->server_random, 32);
    memcpy(keyseed + 32, t->client_random, 32);
    size_t need = (size_t)t->key_len * 2 + 8;
    uint8_t block[32 * 2 + 8];
    tls12_prf(t, t->master, 48, "key expansion", keyseed, 64, block, need);
    memcpy(t->send_key, block, (size_t)t->key_len);
    memcpy(t->recv_key, block + t->key_len, (size_t)t->key_len);
    memcpy(t->send_fixed, block + 2 * t->key_len, 4);
    memcpy(t->recv_fixed, block + 2 * t->key_len + 4, 4);

    /* Client Finished over the transcript so far. */
    uint8_t finished[12], th[48];
    size_t thlen;
    th_hash(t, th, &thlen);
    tls12_prf(t, t->master, 48, "client finished", th, thlen, finished, 12);

    /* ChangeCipherSpec, then the encrypted Finished. */
    uint8_t ccs = 1;
    if (send_record(t, CT_CCS, &ccs, 1) < 0) return -1;
    t->send_enc = true;
    t->send_seq = 0;
    if (hs_send(t, HS_FINISHED, finished, 12) < 0) return -1;

    /* Server CCS + Finished.  hs_peek flips recv_enc when it sees the CCS. */
    if (hs_peek(t, &m) < 0) return -1;
    if (m.htype != HS_FINISHED) { tls_fail(t, "expected server Finished"); return -1; }
    {
        uint8_t expect[12], th2[48];
        size_t th2len;
        th_hash(t, th2, &th2len);
        tls12_prf(t, t->master, 48, "server finished", th2, th2len, expect, 12);
        if (m.len != 12 || !crypto_equal(expect, m.body, 12)) {
            tls_fail(t, "server Finished does not verify");
            return -1;
        }
    }
    hs_consume(t, &m);
    t->authenticated = true;
    return 0;
}

/* ------------------------------------------------------------ lifecycle */

static void free_conn(tls_conn *t) {
    if (!t) return;
    kfree(t->rec);
    kfree(t->txbuf);
    kfree(t->plain);
    kfree(t->hs);
    kfree(t->cert);
    kfree(t);
}

tls_conn *tls_connect(const tls_io *io, const char *hostname, char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (!io || !io->send || !io->recv || !hostname || !*hostname) return NULL;
    size_t hostlen = strlen(hostname);
    if (hostlen >= sizeof ((tls_conn *)0)->host) return NULL;

    tls_conn *t = kzalloc(sizeof *t);
    if (!t) return NULL;
    t->io = *io;
    strncpy(t->host, hostname, sizeof t->host - 1);
    t->rec = kmalloc(TLS_RECORD_MAX);
    t->txbuf = kmalloc(TLS_PLAIN_MAX + 1);
    t->plain = kmalloc(TLS_PLAIN_MAX);
    t->hs = kmalloc(HS_BUF);
    t->cert = kmalloc(CERT_BUF);
    if (!t->rec || !t->txbuf || !t->plain || !t->hs || !t->cert) {
        free_conn(t);
        if (err && errcap) ksnprintf(err, errcap, "out of memory");
        return NULL;
    }
    sha256_init(&t->th256);
    sha384_init(&t->th384);

    crypto_random_bytes(t->client_random, 32);
    t->session_id_len = 32;
    crypto_random_bytes(t->session_id, 32);
    crypto_random_bytes(t->priv, 32);
    x25519_base(t->pub, t->priv);

    uint8_t ch[1024];
    int chlen = build_client_hello(t, ch, sizeof ch);
    if (chlen < 0) {
        tls_fail(t, "could not build ClientHello");
        goto fail;
    }
    if (hs_send(t, HS_CLIENT_HELLO, ch, (size_t)chlen) < 0) {
        tls_fail(t, "could not send ClientHello");
        goto fail;
    }

    hs_msg sh;
    if (hs_peek(t, &sh) < 0) {
        if (!t->err[0]) tls_fail(t, "no ServerHello received");
        goto fail;
    }
    if (sh.htype != HS_SERVER_HELLO) {
        tls_fail(t, "expected ServerHello");
        goto fail;
    }

    int rc;
    /* Peek parses the version without consuming the transcript, so the
     * handshake functions can update it in the right order. */
    if (parse_server_hello(t, &sh) < 0) goto fail;
    if (t->tls12) rc = tls12_handshake(t, &sh);
    else rc = tls13_handshake(t, &sh);
    if (rc < 0) goto fail;

    if (err && errcap) {
        strncpy(err, "ok", errcap - 1);
        err[errcap - 1] = 0;
    }
    return t;

fail:
    if (err && errcap) {
        strncpy(err, t->err[0] ? t->err : "TLS handshake failed", errcap - 1);
        err[errcap - 1] = 0;
    }
    free_conn(t);
    return NULL;
}

long tls_write(tls_conn *t, const void *buf, size_t len) {
    if (!t || !t->authenticated || t->closed) return -1;
    const uint8_t *p = buf;
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done;
        if (chunk > TLS_PLAIN_MAX) chunk = TLS_PLAIN_MAX;
        if (send_record(t, CT_APPDATA, p + done, chunk) < 0) return -1;
        done += chunk;
    }
    return (long)done;
}

static void tls13_key_update(tls_conn *t, bool send) {
    uint8_t next[48];
    expand_label(t, send ? t->c_ap : t->s_ap, "traffic upd", NULL, 0, next,
                 (size_t)t->hash_len);
    if (send) {
        memcpy(t->c_ap, next, sizeof t->c_ap);
        install_traffic(t, t->c_ap, false);
    } else {
        memcpy(t->s_ap, next, sizeof t->s_ap);
        install_traffic(t, t->s_ap, true);
    }
}

static int post_handshake(tls_conn *t, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off + 4 <= len) {
        uint8_t type = buf[off];
        size_t mlen = rd24(buf + off + 1);
        if (off + 4 + mlen > len) return -1;
        if (type == HS_KEY_UPDATE) {
            if (mlen != 1) return -1;
            bool req = buf[off + 4] == 1;
            tls13_key_update(t, false);
            if (req) {
                uint8_t resp[5] = { HS_KEY_UPDATE, 0, 0, 1, 0 };
                if (hs_send(t, HS_KEY_UPDATE, resp + 4, 1) < 0) return -1;
                tls13_key_update(t, true);
            }
        }
        /* NewSessionTicket and anything else post-handshake is ignored. */
        off += 4 + mlen;
    }
    return 0;
}

long tls_read(tls_conn *t, void *buf, size_t len, uint32_t timeout_ms) {
    if (!t || !t->authenticated) return -1;
    (void)timeout_ms;
    uint8_t *out = buf;
    while (t->plain_off >= t->plain_len) {
        if (t->closed) return 0;
        if (t->plain_len) { t->plain_len = t->plain_off = 0; }
        uint8_t type;
        size_t n = 0;
        if (read_record(t, &type, t->plain, TLS_PLAIN_MAX, &n) < 0) return -1;
        t->plain_len = n;
        t->plain_off = 0;
        if (type == CT_APPDATA) break;
        if (type == CT_ALERT) {
            int rc = read_alert(t, t->plain, n);
            if (rc == 1) return 0;
            return -1;
        }
        if (type == CT_HANDSHAKE) {
            if (post_handshake(t, t->plain, n) < 0) return -1;
            t->plain_len = t->plain_off = 0;
            continue;
        }
        if (type == CT_CCS) { t->plain_len = t->plain_off = 0; continue; }
        return -1;
    }
    size_t avail = t->plain_len - t->plain_off;
    size_t take = len < avail ? len : avail;
    memcpy(out, t->plain + t->plain_off, take);
    t->plain_off += take;
    return (long)take;
}

void tls_close(tls_conn *t) {
    if (!t) return;
    if (t->authenticated && !t->closed && !t->close_sent) {
        uint8_t alert[2] = { 1, 0 };
        send_record(t, CT_ALERT, alert, sizeof alert);
        t->close_sent = true;
    }
    free_conn(t);
}

const char *tls_protocol(const tls_conn *t) { return t ? t->proto : "none"; }
const char *tls_cipher_name(const tls_conn *t) { return t ? t->cipher_name : "none"; }
bool tls_authenticated(const tls_conn *t) { return t && t->authenticated; }
int tls_chain_length(const tls_conn *t) { return t ? t->ncert : 0; }

/* ------------------------------------------------------------- self-test */

typedef struct {
    uint8_t buf[8192];
    size_t  len, off;
} memio_t;

static int mem_send(void *ctx, const void *buf, size_t len) {
    memio_t *m = ctx;
    if (m->len + len > sizeof m->buf) return -1;
    memcpy(m->buf + m->len, buf, len);
    m->len += len;
    return (int)len;
}

static long mem_recv(void *ctx, void *buf, size_t len, uint32_t timeout) {
    memio_t *m = ctx;
    (void)timeout;
    if (m->off >= m->len) return 0;
    size_t n = m->len - m->off;
    if (n > len) n = len;
    memcpy(buf, m->buf + m->off, n);
    m->off += n;
    return (long)n;
}

static void hexdec(const char *hex, uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int hi = hex[i * 2] <= '9' ? hex[i * 2] - '0' : (hex[i * 2] | 32) - 'a' + 10;
        int lo = hex[i * 2 + 1] <= '9' ? hex[i * 2 + 1] - '0' : (hex[i * 2 + 1] | 32) - 'a' + 10;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
}

static bool eqhex(const uint8_t *got, const char *want, size_t n) {
    uint8_t b[64];
    if (n > sizeof b) return false;
    hexdec(want, b, n);
    return crypto_equal(got, b, n);
}

int tls_selftest(char *detail, size_t cap) {
    int fails = 0;

    /* RFC 8448 section 3: TLS 1.3 key schedule vectors. */
    tls_conn *t = kzalloc(sizeof *t);
    if (!t) return 1;
    t->rec = kmalloc(TLS_RECORD_MAX);
    t->txbuf = kmalloc(TLS_PLAIN_MAX + 1);
    if (!t->rec || !t->txbuf) { kfree(t->rec); kfree(t->txbuf); kfree(t); return 1; }
    t->is_384 = false;
    t->hash_len = 32;
    t->key_len = 16;
    t->suite = SUITE_AES128;
    sha256_init(&t->th256);
    sha384_init(&t->th384);

    uint8_t early[32], derived[32], empty_hash[32], hs_secret[32];
    size_t ehl = 32;
    hash_bytes(false, "", 0, empty_hash, &ehl);
    hexdec("33ad0a1c607ec03b09e6cd9893680ce210adf300aa1f2660e1b22e10f170f92a", early, 32);
    expand_label(t, early, "derived", empty_hash, 32, derived, 32);
    if (!eqhex(derived, "6f2615a108c702c5678f54fc9dbab69716c076189c48250cebeac3576c3611ba", 32))
        fails++;                                  /* Derive-Secret("derived") */

    uint8_t shared[32];
    memset(shared, 0x11, sizeof shared);
    hkdf_extract(false, derived, 32, shared, 32, hs_secret);
    (void)hs_secret;

    /* Traffic key and IV expansion (RFC 8448, client handshake traffic). */
    uint8_t c_hs[32], key[16], iv[12], finished_key[32];
    hexdec("b3eddb126e067f35a780b3abf45e2d8f3b1a950738f52e9600746a0e27a55a21", c_hs, 32);
    expand_label(t, c_hs, "key", NULL, 0, key, 16);
    if (!eqhex(key, "dbfaa693d1762c5b666af5d950258d01", 16)) fails++;
    expand_label(t, c_hs, "iv", NULL, 0, iv, 12);
    if (!eqhex(iv, "5bd3c71b836e0b76bb73265f", 12)) fails++;
    expand_label(t, c_hs, "finished", NULL, 0, finished_key, 32);
    if (!eqhex(finished_key,
               "b80ad01015fb2f0bd65ff7d4da5d6bf83f84821d1f87fdc7d3c75b5a7b42d9c4", 32))
        fails++;

    /* Finished = HMAC(finished_key, transcript hash through server Finished). */
    uint8_t th[32], fin[32];
    hexdec("9608102a0f1ccc6db6250b7b7e417b1a000eaada3daae4777a7686c9ff83df13", th, 32);
    hmac_sha256(finished_key, 32, th, 32, fin);
    if (!eqhex(fin, "a8ec436d677634ae525ac1fcebe11a039ec17694fac6e98527b642f2edd5ce61", 32))
        fails++;

    /* Record layer: encrypt a record, decrypt it, then tamper with the tag. */
    memio_t *m = kzalloc(sizeof *m);
    if (!m) { kfree(t); return fails + 1; }
    tls_io io = { mem_send, mem_recv, m };
    t->io = io;
    t->tls12 = false;
    t->send_enc = t->recv_enc = true;
    memcpy(t->send_key, key, 16);
    memcpy(t->recv_key, key, 16);
    memcpy(t->send_iv, iv, 12);
    memcpy(t->recv_iv, iv, 12);
    t->send_seq = t->recv_seq = 0;
    static const char payload[] = "record round trip";
    if (send_record(t, CT_APPDATA, payload, sizeof payload - 1) < 0) fails++;

    uint8_t rec[256];
    size_t rec_len = 0;
    uint8_t rtype;
    if (read_record(t, &rtype, rec, sizeof rec, &rec_len) < 0) fails++;
    else if (rtype != CT_APPDATA || rec_len != sizeof payload - 1 ||
             memcmp(rec, payload, rec_len)) fails++;

    /* A flipped ciphertext byte must fail authentication. */
    t->send_seq = 1;
    t->recv_seq = 1;
    m->len = 0;
    send_record(t, CT_APPDATA, payload, sizeof payload - 1);
    m->buf[5 + 3] ^= 0x40;
    m->off = 0;
    t->recv_seq = 1;
    if (read_record(t, &rtype, rec, sizeof rec, &rec_len) == 0) fails++;

    /* Truncated record must be refused rather than blocking or reading on. */
    m->len = 3;
    m->off = 0;
    t->recv_seq = 2;
    if (read_record(t, &rtype, rec, sizeof rec, &rec_len) == 0) fails++;

    kfree(m);
    kfree(t->rec);
    kfree(t->txbuf);
    kfree(t);

    if (cap) {
        if (fails) ksnprintf(detail, cap, "%d TLS self-test checks failed", fails);
        else ksnprintf(detail, cap, "RFC 8448 key schedule, AEAD record round trip, tamper rejected");
    }
    return fails;
}
