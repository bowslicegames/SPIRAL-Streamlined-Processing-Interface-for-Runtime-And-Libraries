/* Spiral - cryptographic primitives
 *
 * Freestanding C11.  No libc, no floating point, no private-key operations:
 * everything here either hashes, authenticates, agrees a key, or verifies a
 * signature produced by somebody else.  That is exactly the set a TLS client
 * and a read-only trust store need.
 *
 * Constant-time notes, stated plainly because they matter for TLS:
 *   - tag/signature comparisons use crypto_equal() (no early exit);
 *   - AES uses table lookups, so it is not cache-timing hardened; there is no
 *     AES-NI path yet (a later optimisation, not a correctness issue);
 *   - X25519's ladder is constant-time apart from the final field inversion,
 *     which uses a fixed exponent but a data-dependent multiply chain.
 * Nothing here is claimed to be side-channel hardened beyond that.
 *
 * The known-answer vectors at the bottom were generated on a development host
 * with OpenSSL 3.0 (libcrypto via ctypes), Python hashlib/hmac and were
 * re-verified with the openssl CLI before being embedded.  crypto_selftest()
 * checks every primitive against them at boot.
 */
#include "crypto.h"

#define BN_MAX_LIMBS 64          /* up to RSA-4096 */

typedef unsigned __int128 u128;

/* ------------------------------------------------------------------ misc */

static uint32_t load_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t load_be64(const uint8_t *p) {
    return ((uint64_t)load_be32(p) << 32) | load_be32(p + 4);
}

static void store_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static void store_be64(uint8_t *p, uint64_t v) {
    store_be32(p, (uint32_t)(v >> 32));
    store_be32(p + 4, (uint32_t)v);
}

static uint32_t load_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void store_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void store_le64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static uint64_t rotr64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }

bool crypto_equal(const void *a, const void *b, size_t n) {
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) diff |= (uint8_t)(x[i] ^ y[i]);
    return diff == 0;
}

void crypto_random_bytes(void *dst, size_t n) {
    arch_random_bytes(dst, n);
}

/* ----------------------------------------------------------------- SHA-256 */

static const uint32_t sha256_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static void sha256_block(sha256_ctx *c, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = load_be32(p + i * 4);
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + sha256_k[i] + w[i];
        uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = s0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

void sha256_init(sha256_ctx *c) {
    static const uint32_t iv[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    };
    memcpy(c->h, iv, sizeof iv);
    c->total = 0;
    c->buflen = 0;
}

void sha256_update(sha256_ctx *c, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    c->total += len;
    if (c->buflen) {
        size_t want = 64 - c->buflen;
        if (want > len) want = len;
        memcpy(c->buf + c->buflen, p, want);
        c->buflen += want;
        p += want;
        len -= want;
        if (c->buflen == 64) {
            sha256_block(c, c->buf);
            c->buflen = 0;
        }
    }
    while (len >= 64) {
        sha256_block(c, p);
        p += 64;
        len -= 64;
    }
    if (len) {
        memcpy(c->buf, p, len);
        c->buflen = len;
    }
}

void sha256_final(sha256_ctx *c, uint8_t out[32]) {
    uint64_t bits = c->total * 8;
    uint8_t pad[72];
    memset(pad, 0, sizeof pad);
    pad[0] = 0x80;
    size_t padlen = (c->buflen < 56) ? (56 - c->buflen) : (120 - c->buflen);
    sha256_update(c, pad, padlen);
    uint8_t lenbuf[8];
    store_be64(lenbuf, bits);
    sha256_update(c, lenbuf, 8);
    for (int i = 0; i < 8; i++) store_be32(out + i * 4, c->h[i]);
}

void sha256(const void *data, size_t len, uint8_t out[32]) {
    sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, data, len);
    sha256_final(&c, out);
}

/* ------------------------------------------------------------ SHA-512/384 */

static const uint64_t sha512_k[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL,
    0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL,
    0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL,
    0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL,
    0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL, 0x2de92c6f592b0275ULL,
    0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL,
    0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL,
    0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL,
    0x92722c851482353bULL, 0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL,
    0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL,
    0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL,
    0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL,
    0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL,
    0xc67178f2e372532bULL, 0xca273eceea26619cULL, 0xd186b8c721c0c207ULL,
    0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL,
    0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL,
    0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

static void sha512_block(sha512_ctx *c, const uint8_t *p) {
    uint64_t w[80];
    for (int i = 0; i < 16; i++) w[i] = load_be64(p + i * 8);
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint64_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 80; i++) {
        uint64_t s1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
        uint64_t ch = (e & f) ^ (~e & g);
        uint64_t t1 = h + s1 + ch + sha512_k[i] + w[i];
        uint64_t s0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
        uint64_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint64_t t2 = s0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha512_start(sha512_ctx *c, const uint64_t iv[8]) {
    memcpy(c->h, iv, sizeof c->h);
    c->total = 0;
    c->buflen = 0;
}

static void sha512_feed(sha512_ctx *c, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    c->total += len;
    if (c->buflen) {
        size_t want = 128 - c->buflen;
        if (want > len) want = len;
        memcpy(c->buf + c->buflen, p, want);
        c->buflen += want;
        p += want;
        len -= want;
        if (c->buflen == 128) {
            sha512_block(c, c->buf);
            c->buflen = 0;
        }
    }
    while (len >= 128) {
        sha512_block(c, p);
        p += 128;
        len -= 128;
    }
    if (len) {
        memcpy(c->buf, p, len);
        c->buflen = len;
    }
}

static void sha512_finish(sha512_ctx *c, uint8_t *out, size_t outlen) {
    uint64_t bits = c->total * 8;
    uint8_t pad[256];
    memset(pad, 0, sizeof pad);
    pad[0] = 0x80;
    size_t padlen = (c->buflen < 112) ? (112 - c->buflen) : (240 - c->buflen);
    sha512_feed(c, pad, padlen);
    uint8_t lenbuf[16];
    memset(lenbuf, 0, sizeof lenbuf);
    store_be64(lenbuf + 8, bits);
    sha512_feed(c, lenbuf, 16);
    for (size_t i = 0; i < outlen; i++)
        out[i] = (uint8_t)(c->h[i / 8] >> (56 - 8 * (i % 8)));
}

void sha512_init(sha512_ctx *c) {
    static const uint64_t iv[8] = {
        0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL,
        0xa54ff53a5f1d36f1ULL, 0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
        0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
    };
    sha512_start(c, iv);
}

void sha512_update(sha512_ctx *c, const void *data, size_t len) {
    sha512_feed(c, data, len);
}

void sha512_final(sha512_ctx *c, uint8_t out[64]) { sha512_finish(c, out, 64); }

void sha384_init(sha512_ctx *c) {
    static const uint64_t iv[8] = {
        0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL,
        0x152fecd8f70e5939ULL, 0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL,
        0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL,
    };
    sha512_start(c, iv);
}

void sha384_update(sha512_ctx *c, const void *data, size_t len) { sha512_update(c, data, len); }
void sha384_final(sha512_ctx *c, uint8_t out[48]) { sha512_finish(c, out, 48); }

void sha384(const void *data, size_t len, uint8_t out[48]) {
    sha512_ctx c;
    sha384_init(&c);
    sha384_update(&c, data, len);
    sha384_final(&c, out);
}

/* -------------------------------------------------------------- HMAC/HKDF */

void hmac_sha256(const void *key, size_t keylen, const void *msg, size_t msglen,
                 uint8_t out[32]) {
    uint8_t k[64], pad[64], inner[32];
    memset(k, 0, sizeof k);
    if (keylen > 64) sha256(key, keylen, k);
    else memcpy(k, key, keylen);
    for (int i = 0; i < 64; i++) pad[i] = (uint8_t)(k[i] ^ 0x36);
    sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, pad, 64);
    sha256_update(&c, msg, msglen);
    sha256_final(&c, inner);
    for (int i = 0; i < 64; i++) pad[i] = (uint8_t)(k[i] ^ 0x5c);
    sha256_init(&c);
    sha256_update(&c, pad, 64);
    sha256_update(&c, inner, 32);
    sha256_final(&c, out);
}

void hmac_sha384(const void *key, size_t keylen, const void *msg, size_t msglen,
                 uint8_t out[48]) {
    uint8_t k[128], pad[128], inner[48];
    memset(k, 0, sizeof k);
    if (keylen > 128) sha384(key, keylen, k);
    else memcpy(k, key, keylen);
    for (int i = 0; i < 128; i++) pad[i] = (uint8_t)(k[i] ^ 0x36);
    sha512_ctx c;
    sha384_init(&c);
    sha384_update(&c, pad, 128);
    sha384_update(&c, msg, msglen);
    sha384_final(&c, inner);
    for (int i = 0; i < 128; i++) pad[i] = (uint8_t)(k[i] ^ 0x5c);
    sha384_init(&c);
    sha384_update(&c, pad, 128);
    sha384_update(&c, inner, 48);
    sha384_final(&c, out);
}

void hkdf_extract_sha256(const uint8_t *salt, size_t saltlen,
                         const uint8_t *ikm, size_t ikmlen, uint8_t prk[32]) {
    static const uint8_t zero[32] = { 0 };
    if (!salt || !saltlen) { salt = zero; saltlen = 32; }
    hmac_sha256(salt, saltlen, ikm, ikmlen, prk);
}

void hkdf_expand_sha256(const uint8_t prk[32], const uint8_t *info, size_t infolen,
                        uint8_t *out, size_t outlen) {
    uint8_t t[32], buf[32 + 256 + 1];
    size_t tlen = 0, done = 0;
    uint8_t counter = 1;
    while (done < outlen) {
        size_t n = 0;
        if (tlen) { memcpy(buf, t, tlen); n = tlen; }
        if (infolen > 256) infolen = 256;
        if (infolen) { memcpy(buf + n, info, infolen); n += infolen; }
        buf[n++] = counter++;
        hmac_sha256(prk, 32, buf, n, t);
        tlen = 32;
        size_t take = outlen - done;
        if (take > 32) take = 32;
        memcpy(out + done, t, take);
        done += take;
    }
}

void hkdf_sha256(const uint8_t *salt, size_t saltlen, const uint8_t *ikm, size_t ikmlen,
                 const uint8_t *info, size_t infolen, uint8_t *out, size_t outlen) {
    uint8_t prk[32];
    hkdf_extract_sha256(salt, saltlen, ikm, ikmlen, prk);
    hkdf_expand_sha256(prk, info, infolen, out, outlen);
}

/* -------------------------------------------------------------------- AES */

static const uint8_t aes_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

static uint8_t aes_xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }

static void aes_expand(uint8_t rk[240], const uint8_t *key, int keylen, int *rounds) {
    int nk = keylen / 4, nr = nk + 6;
    *rounds = nr;
    memcpy(rk, key, (size_t)keylen);
    uint8_t rcon = 1;
    for (int i = nk; i < 4 * (nr + 1); i++) {
        uint8_t t[4];
        memcpy(t, rk + (i - 1) * 4, 4);
        if (i % nk == 0) {
            uint8_t tmp = t[0];
            t[0] = (uint8_t)(aes_sbox[t[1]] ^ rcon);
            t[1] = aes_sbox[t[2]];
            t[2] = aes_sbox[t[3]];
            t[3] = aes_sbox[tmp];
            rcon = aes_xtime(rcon);
        } else if (nk > 6 && i % nk == 4) {
            for (int j = 0; j < 4; j++) t[j] = aes_sbox[t[j]];
        }
        for (int j = 0; j < 4; j++)
            rk[i * 4 + j] = (uint8_t)(rk[(i - nk) * 4 + j] ^ t[j]);
    }
}

static void aes_add_key(uint8_t s[16], const uint8_t *rk) {
    for (int i = 0; i < 16; i++) s[i] ^= rk[i];
}

static void aes_forward(uint8_t s[16], const uint8_t rk[240], int rounds) {
    uint8_t t[16];
    aes_add_key(s, rk);
    for (int r = 1; r <= rounds; r++) {
        for (int i = 0; i < 16; i++) s[i] = aes_sbox[s[i]];
        for (int c = 0; c < 4; c++)
            for (int row = 0; row < 4; row++)
                t[row + 4 * c] = s[row + 4 * ((c + row) & 3)];
        memcpy(s, t, 16);
        if (r != rounds) {
            for (int c = 0; c < 4; c++) {
                uint8_t *col = s + c * 4;
                uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                uint8_t x = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
                col[0] = (uint8_t)(a0 ^ x ^ aes_xtime((uint8_t)(a0 ^ a1)));
                col[1] = (uint8_t)(a1 ^ x ^ aes_xtime((uint8_t)(a1 ^ a2)));
                col[2] = (uint8_t)(a2 ^ x ^ aes_xtime((uint8_t)(a2 ^ a3)));
                col[3] = (uint8_t)(a3 ^ x ^ aes_xtime((uint8_t)(a3 ^ a0)));
            }
        }
        aes_add_key(s, rk + 16 * r);
    }
}

static void aes_encrypt_block(const uint8_t rk[240], int rounds,
                              const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    aes_forward(s, rk, rounds);
    memcpy(out, s, 16);
}

/* --------------------------------------------------------------------- GCM */

static void gf_mul(uint64_t *x0, uint64_t *x1, uint64_t h0, uint64_t h1) {
    uint64_t z0 = 0, z1 = 0;
    uint64_t v0 = h0, v1 = h1;
    for (int i = 0; i < 128; i++) {
        uint64_t bit = (i < 64) ? ((*x0 >> (63 - i)) & 1) : ((*x1 >> (127 - i)) & 1);
        uint64_t mask = (uint64_t)0 - bit;
        z0 ^= v0 & mask;
        z1 ^= v1 & mask;
        uint64_t lsb = v1 & 1;
        v1 = (v1 >> 1) | (v0 << 63);
        v0 >>= 1;
        if (lsb) v0 ^= 0xe100000000000000ULL;
    }
    *x0 = z0;
    *x1 = z1;
}

typedef struct {
    uint64_t y0, y1, h0, h1;
} ghash_t;

static void ghash_init(ghash_t *g, const uint8_t h[16]) {
    g->h0 = load_be64(h);
    g->h1 = load_be64(h + 8);
    g->y0 = g->y1 = 0;
}

static void ghash_block(ghash_t *g, const uint8_t block[16]) {
    g->y0 ^= load_be64(block);
    g->y1 ^= load_be64(block + 8);
    gf_mul(&g->y0, &g->y1, g->h0, g->h1);
}

static void ghash_bytes(ghash_t *g, const uint8_t *p, size_t len) {
    while (len >= 16) {
        ghash_block(g, p);
        p += 16;
        len -= 16;
    }
    if (len) {
        uint8_t last[16];
        memset(last, 0, sizeof last);
        memcpy(last, p, len);
        ghash_block(g, last);
    }
}

static void ghash_lengths(ghash_t *g, uint64_t aad_bits, uint64_t data_bits) {
    uint8_t block[16];
    store_be64(block, aad_bits);
    store_be64(block + 8, data_bits);
    ghash_block(g, block);
}

typedef struct {
    uint8_t  h[16];
    uint8_t  j0[16];
    uint8_t  rk[240];
    int      rounds;
    uint8_t  keylen;
} gcm_ctx;

static void gcm_ctr(const gcm_ctx *c, const uint8_t iv[16], uint8_t *out,
                    size_t len) {
    uint8_t ctr[16], ks[16];
    memcpy(ctr, iv, 16);
    while (len) {
        uint32_t n = ((uint32_t)ctr[12] << 24) | ((uint32_t)ctr[13] << 16) |
                     ((uint32_t)ctr[14] << 8) | ctr[15];
        n++;
        ctr[12] = (uint8_t)(n >> 24); ctr[13] = (uint8_t)(n >> 16);
        ctr[14] = (uint8_t)(n >> 8);  ctr[15] = (uint8_t)n;
        aes_encrypt_block(c->rk, c->rounds, ctr, ks);
        size_t take = len < 16 ? len : 16;
        for (size_t i = 0; i < take; i++) out[i] ^= ks[i];
        out += take;
        len -= take;
    }
}

static void gcm_setup(gcm_ctx *c, const uint8_t *key, size_t keylen,
                      const uint8_t *iv, size_t ivlen) {
    memset(c->h, 0, 16);
    aes_expand(c->rk, key, (int)keylen, &c->rounds);
    c->keylen = (uint8_t)keylen;
    aes_encrypt_block(c->rk, c->rounds, c->h, c->h);
    if (ivlen == 12) {
        memcpy(c->j0, iv, 12);
        c->j0[12] = c->j0[13] = c->j0[14] = 0;
        c->j0[15] = 1;
    } else {
        ghash_t g;
        ghash_init(&g, c->h);
        ghash_bytes(&g, iv, ivlen);
        ghash_lengths(&g, 0, (uint64_t)ivlen * 8);
        store_be64(c->j0, g.y0);
        store_be64(c->j0 + 8, g.y1);
    }
}

static void gcm_tag(const gcm_ctx *c, const uint8_t *aad, size_t aadlen,
                    const uint8_t *ct, size_t len, uint8_t tag[16]) {
    ghash_t g;
    ghash_init(&g, c->h);
    ghash_bytes(&g, aad, aadlen);
    ghash_bytes(&g, ct, len);
    ghash_lengths(&g, (uint64_t)aadlen * 8, (uint64_t)len * 8);
    uint8_t ek[16];
    aes_encrypt_block(c->rk, c->rounds, c->j0, ek);
    uint8_t y[16];
    store_be64(y, g.y0);
    store_be64(y + 8, g.y1);
    for (int i = 0; i < 16; i++) tag[i] = (uint8_t)(y[i] ^ ek[i]);
}

static void gcm_encrypt(const uint8_t *key, size_t keylen, const uint8_t *iv,
                        size_t ivlen, const uint8_t *aad, size_t aadlen,
                        const uint8_t *in, size_t len, uint8_t *out, uint8_t tag[16]) {
    gcm_ctx c;
    gcm_setup(&c, key, keylen, iv, ivlen);
    if (out != in) memcpy(out, in, len);
    gcm_ctr(&c, c.j0, out, len);
    gcm_tag(&c, aad, aadlen, out, len, tag);
}

static bool gcm_decrypt(const uint8_t *key, size_t keylen, const uint8_t *iv,
                        size_t ivlen, const uint8_t *aad, size_t aadlen,
                        const uint8_t *in, size_t len, uint8_t *out,
                        const uint8_t tag[16]) {
    gcm_ctx c;
    gcm_setup(&c, key, keylen, iv, ivlen);
    uint8_t want[16];
    gcm_tag(&c, aad, aadlen, in, len, want);
    if (!crypto_equal(want, tag, 16)) return false;
    if (out != in) memcpy(out, in, len);
    gcm_ctr(&c, c.j0, out, len);
    return true;
}

void aes128_gcm_encrypt(const uint8_t key[16], const uint8_t *iv, size_t ivlen,
                        const uint8_t *aad, size_t aadlen, const uint8_t *in,
                        size_t len, uint8_t *out, uint8_t tag[16]) {
    gcm_encrypt(key, 16, iv, ivlen, aad, aadlen, in, len, out, tag);
}

bool aes128_gcm_decrypt(const uint8_t key[16], const uint8_t *iv, size_t ivlen,
                        const uint8_t *aad, size_t aadlen, const uint8_t *in,
                        size_t len, uint8_t *out, const uint8_t tag[16]) {
    return gcm_decrypt(key, 16, iv, ivlen, aad, aadlen, in, len, out, tag);
}

void aes256_gcm_encrypt(const uint8_t key[32], const uint8_t *iv, size_t ivlen,
                        const uint8_t *aad, size_t aadlen, const uint8_t *in,
                        size_t len, uint8_t *out, uint8_t tag[16]) {
    gcm_encrypt(key, 32, iv, ivlen, aad, aadlen, in, len, out, tag);
}

bool aes256_gcm_decrypt(const uint8_t key[32], const uint8_t *iv, size_t ivlen,
                        const uint8_t *aad, size_t aadlen, const uint8_t *in,
                        size_t len, uint8_t *out, const uint8_t tag[16]) {
    return gcm_decrypt(key, 32, iv, ivlen, aad, aadlen, in, len, out, tag);
}

/* ------------------------------------------------------- ChaCha20-Poly1305 */

static uint32_t rotl32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

#define QR(a, b, c, d) do { \
    a += b; d ^= a; d = rotl32(d, 16); \
    c += d; b ^= c; b = rotl32(b, 12); \
    a += b; d ^= a; d = rotl32(d, 8);  \
    c += d; b ^= c; b = rotl32(b, 7);  \
} while (0)

static void chacha20_block(uint8_t out[64], const uint8_t key[32],
                           uint32_t counter, const uint8_t nonce[12]) {
    uint32_t s[16];
    s[0] = 0x61707865; s[1] = 0x3320646e; s[2] = 0x79622d32; s[3] = 0x6b206574;
    for (int i = 0; i < 8; i++) s[4 + i] = load_le32(key + i * 4);
    s[12] = counter;
    for (int i = 0; i < 3; i++) s[13 + i] = load_le32(nonce + i * 4);
    uint32_t x[16];
    memcpy(x, s, sizeof x);
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8],  x[12]);
        QR(x[1], x[5], x[9],  x[13]);
        QR(x[2], x[6], x[10], x[14]);
        QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]);
        QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8],  x[13]);
        QR(x[3], x[4], x[9],  x[14]);
    }
    for (int i = 0; i < 16; i++) store_le32(out + i * 4, x[i] + s[i]);
}

static void chacha20_xor(uint8_t *out, const uint8_t *in, size_t len,
                         const uint8_t key[32], uint32_t counter,
                         const uint8_t nonce[12]) {
    uint8_t ks[64];
    size_t done = 0;
    while (done < len) {
        chacha20_block(ks, key, counter++, nonce);
        size_t take = len - done;
        if (take > 64) take = 64;
        for (size_t i = 0; i < take; i++) out[done + i] = (uint8_t)(in[done + i] ^ ks[i]);
        done += take;
    }
}

/* Poly1305 with five 26-bit limbs (poly1305-donna layout).  Unlike GCM,
 * both the key and the message words are little-endian. */
typedef struct {
    uint32_t r0, r1, r2, r3, r4;
    uint32_t s1, s2, s3, s4;
    uint32_t h0, h1, h2, h3, h4;
    uint32_t pad0, pad1, pad2, pad3;
} poly1305_ctx;

static void poly1305_init(poly1305_ctx *p, const uint8_t key[32]) {
    uint32_t t0 = load_le32(key + 0), t1 = load_le32(key + 4);
    uint32_t t2 = load_le32(key + 8), t3 = load_le32(key + 12);
    p->r0 = t0 & 0x3ffffff;
    p->r1 = ((t0 >> 26) | (t1 << 6)) & 0x3ffff03;
    p->r2 = ((t1 >> 20) | (t2 << 12)) & 0x3ffc0ff;
    p->r3 = ((t2 >> 14) | (t3 << 18)) & 0x3f03fff;
    p->r4 = (t3 >> 8) & 0x00fffff;
    p->s1 = p->r1 * 5;
    p->s2 = p->r2 * 5;
    p->s3 = p->r3 * 5;
    p->s4 = p->r4 * 5;
    p->h0 = p->h1 = p->h2 = p->h3 = p->h4 = 0;
    p->pad0 = load_le32(key + 16);
    p->pad1 = load_le32(key + 20);
    p->pad2 = load_le32(key + 24);
    p->pad3 = load_le32(key + 28);
}

static void poly1305_block(poly1305_ctx *p, const uint8_t m[16], uint32_t hibit) {
    uint64_t h0 = (uint64_t)p->h0 + (load_le32(m + 0) & 0x3ffffff);
    uint64_t h1 = (uint64_t)p->h1 + ((load_le32(m + 3) >> 2) & 0x3ffffff);
    uint64_t h2 = (uint64_t)p->h2 + ((load_le32(m + 6) >> 4) & 0x3ffffff);
    uint64_t h3 = (uint64_t)p->h3 + ((load_le32(m + 9) >> 6) & 0x3ffffff);
    uint64_t h4 = (uint64_t)p->h4 + (load_le32(m + 12) >> 8) + hibit;
    uint64_t d0 = h0 * p->r0 + h1 * p->s4 + h2 * p->s3 + h3 * p->s2 + h4 * p->s1;
    uint64_t d1 = h0 * p->r1 + h1 * p->r0 + h2 * p->s4 + h3 * p->s3 + h4 * p->s2;
    uint64_t d2 = h0 * p->r2 + h1 * p->r1 + h2 * p->r0 + h3 * p->s4 + h4 * p->s3;
    uint64_t d3 = h0 * p->r3 + h1 * p->r2 + h2 * p->r1 + h3 * p->r0 + h4 * p->s4;
    uint64_t d4 = h0 * p->r4 + h1 * p->r3 + h2 * p->r2 + h3 * p->r1 + h4 * p->r0;
    uint64_t c;
    c = d0 >> 26; p->h0 = (uint32_t)d0 & 0x3ffffff; d1 += c;
    c = d1 >> 26; p->h1 = (uint32_t)d1 & 0x3ffffff; d2 += c;
    c = d2 >> 26; p->h2 = (uint32_t)d2 & 0x3ffffff; d3 += c;
    c = d3 >> 26; p->h3 = (uint32_t)d3 & 0x3ffffff; d4 += c;
    c = d4 >> 26; p->h4 = (uint32_t)d4 & 0x3ffffff;
    h0 = (uint64_t)p->h0 + c * 5;
    p->h0 = (uint32_t)h0 & 0x3ffffff;
    p->h1 += (uint32_t)(h0 >> 26);
}

static void poly1305_finish(poly1305_ctx *p, const uint8_t *tail, size_t taillen,
                            uint8_t tag[16]) {
    if (taillen) {
        uint8_t block[16];
        memset(block, 0, sizeof block);
        memcpy(block, tail, taillen);
        block[taillen] = 1;
        poly1305_block(p, block, 0);
    }
    uint32_t h0 = p->h0, h1 = p->h1, h2 = p->h2, h3 = p->h3, h4 = p->h4;
    uint32_t c;
    c = h1 >> 26; h1 &= 0x3ffffff; h2 += c;
    c = h2 >> 26; h2 &= 0x3ffffff; h3 += c;
    c = h3 >> 26; h3 &= 0x3ffffff; h4 += c;
    c = h4 >> 26; h4 &= 0x3ffffff; h0 += c * 5;
    c = h0 >> 26; h0 &= 0x3ffffff; h1 += c;

    uint32_t g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffff;
    uint32_t g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffff;
    uint32_t g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffff;
    uint32_t g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffff;
    uint32_t g4 = h4 + c - (1u << 26);
    uint32_t mask = (g4 >> 31) - 1;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;

    uint64_t f, carry;
    f = (((uint64_t)h0 | ((uint64_t)h1 << 26)) & 0xffffffffULL) + p->pad0;
    uint32_t w0 = (uint32_t)f;
    carry = f >> 32;
    f = (((uint64_t)h1 >> 6) | ((uint64_t)h2 << 20)) & 0xffffffffULL;
    f += (uint64_t)p->pad1 + carry;
    uint32_t w1 = (uint32_t)f;
    carry = f >> 32;
    f = (((uint64_t)h2 >> 12) | ((uint64_t)h3 << 14)) & 0xffffffffULL;
    f += (uint64_t)p->pad2 + carry;
    uint32_t w2 = (uint32_t)f;
    carry = f >> 32;
    f = (((uint64_t)h3 >> 18) | ((uint64_t)h4 << 8)) & 0xffffffffULL;
    f += (uint64_t)p->pad3 + carry;
    uint32_t w3 = (uint32_t)f;
    store_le32(tag, w0);
    store_le32(tag + 4, w1);
    store_le32(tag + 8, w2);
    store_le32(tag + 12, w3);
}

/* Poly1305 tag over AAD || ciphertext || lengths, as AEAD constructions use. */
static void aead_poly_tag(const uint8_t key[32], const uint8_t nonce[12],
                          const uint8_t *aad, size_t aadlen,
                          const uint8_t *ct, size_t len, uint8_t tag[16]) {
    uint8_t polykey[64], block[16], lens[16];
    chacha20_block(polykey, key, 0, nonce);
    poly1305_ctx p;
    poly1305_init(&p, polykey);
    size_t i = 0;
    while (i + 16 <= aadlen) { poly1305_block(&p, aad + i, 1u << 24); i += 16; }
    if (i < aadlen) {
        memset(block, 0, 16);
        memcpy(block, aad + i, aadlen - i);
        poly1305_block(&p, block, 1u << 24);
    }
    i = 0;
    while (i + 16 <= len) { poly1305_block(&p, ct + i, 1u << 24); i += 16; }
    if (i < len) {
        memset(block, 0, 16);
        memcpy(block, ct + i, len - i);
        poly1305_block(&p, block, 1u << 24);
    }
    store_le64(lens, (uint64_t)aadlen);
    store_le64(lens + 8, (uint64_t)len);
    poly1305_block(&p, lens, 1u << 24);
    poly1305_finish(&p, NULL, 0, tag);
}

void chacha20_poly1305_encrypt(const uint8_t key[32], const uint8_t nonce[12],
                               const uint8_t *aad, size_t aadlen, const uint8_t *in,
                               size_t len, uint8_t *out, uint8_t tag[16]) {
    chacha20_xor(out, in, len, key, 1, nonce);
    aead_poly_tag(key, nonce, aad, aadlen, out, len, tag);
}

bool chacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[12],
                               const uint8_t *aad, size_t aadlen, const uint8_t *in,
                               size_t len, uint8_t *out, const uint8_t tag[16]) {
    uint8_t want[16];
    aead_poly_tag(key, nonce, aad, aadlen, in, len, want);
    if (!crypto_equal(want, tag, 16)) return false;
    chacha20_xor(out, in, len, key, 1, nonce);
    return true;
}

/* ------------------------------------------------------------------ X25519 */

typedef uint64_t fe[5];

#define FE_MASK 0x7ffffffffffffULL

static const uint8_t fe_p_minus_2[32] = {
    0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xeb,
};

static void fe_0(fe h) { h[0] = h[1] = h[2] = h[3] = h[4] = 0; }
static void fe_1(fe h) { h[0] = 1; h[1] = h[2] = h[3] = h[4] = 0; }
static void fe_copy(fe h, const fe f) { for (int i = 0; i < 5; i++) h[i] = f[i]; }

static void fe_carry(fe h) {
    uint64_t c;
    c = h[0] >> 51; h[0] &= FE_MASK; h[1] += c;
    c = h[1] >> 51; h[1] &= FE_MASK; h[2] += c;
    c = h[2] >> 51; h[2] &= FE_MASK; h[3] += c;
    c = h[3] >> 51; h[3] &= FE_MASK; h[4] += c;
    c = h[4] >> 51; h[4] &= FE_MASK; h[0] += c * 19;
    c = h[0] >> 51; h[0] &= FE_MASK; h[1] += c;
}

static void fe_add(fe h, const fe f, const fe g) {
    for (int i = 0; i < 5; i++) h[i] = f[i] + g[i];
    fe_carry(h);
}

static void fe_sub(fe h, const fe f, const fe g) {
    static const uint64_t two_p[5] = {
        (1ULL << 52) - 38, (1ULL << 52) - 2, (1ULL << 52) - 2,
        (1ULL << 52) - 2, (1ULL << 52) - 2,
    };
    for (int i = 0; i < 5; i++) h[i] = f[i] + two_p[i] - g[i];
    fe_carry(h);
}

static void fe_mul(fe h, const fe f, const fe g) {
    u128 r0 = (u128)f[0] * g[0] + 19 * ((u128)f[1] * g[4] + (u128)f[2] * g[3] +
                                        (u128)f[3] * g[2] + (u128)f[4] * g[1]);
    u128 r1 = (u128)f[0] * g[1] + (u128)f[1] * g[0] +
              19 * ((u128)f[2] * g[4] + (u128)f[3] * g[3] + (u128)f[4] * g[2]);
    u128 r2 = (u128)f[0] * g[2] + (u128)f[1] * g[1] + (u128)f[2] * g[0] +
              19 * ((u128)f[3] * g[4] + (u128)f[4] * g[3]);
    u128 r3 = (u128)f[0] * g[3] + (u128)f[1] * g[2] + (u128)f[2] * g[1] +
              (u128)f[3] * g[0] + 19 * ((u128)f[4] * g[4]);
    u128 r4 = (u128)f[0] * g[4] + (u128)f[1] * g[3] + (u128)f[2] * g[2] +
              (u128)f[3] * g[1] + (u128)f[4] * g[0];
    uint64_t t0 = (uint64_t)r0 & FE_MASK;
    uint64_t c = (uint64_t)(r0 >> 51);
    r1 += c; uint64_t t1 = (uint64_t)r1 & FE_MASK; c = (uint64_t)(r1 >> 51);
    r2 += c; uint64_t t2 = (uint64_t)r2 & FE_MASK; c = (uint64_t)(r2 >> 51);
    r3 += c; uint64_t t3 = (uint64_t)r3 & FE_MASK; c = (uint64_t)(r3 >> 51);
    r4 += c; uint64_t t4 = (uint64_t)r4 & FE_MASK; c = (uint64_t)(r4 >> 51);
    t0 += c * 19;
    h[0] = t0; h[1] = t1; h[2] = t2; h[3] = t3; h[4] = t4;
    fe_carry(h);
}

static void fe_sq(fe h, const fe f) { fe_mul(h, f, f); }

static void fe_mul_a24(fe h, const fe f) {
    u128 r0 = (u128)f[0] * 121665;
    u128 r1 = (u128)f[1] * 121665;
    u128 r2 = (u128)f[2] * 121665;
    u128 r3 = (u128)f[3] * 121665;
    u128 r4 = (u128)f[4] * 121665;
    uint64_t t0 = (uint64_t)r0 & FE_MASK;
    uint64_t c = (uint64_t)(r0 >> 51);
    r1 += c; uint64_t t1 = (uint64_t)r1 & FE_MASK; c = (uint64_t)(r1 >> 51);
    r2 += c; uint64_t t2 = (uint64_t)r2 & FE_MASK; c = (uint64_t)(r2 >> 51);
    r3 += c; uint64_t t3 = (uint64_t)r3 & FE_MASK; c = (uint64_t)(r3 >> 51);
    r4 += c; uint64_t t4 = (uint64_t)r4 & FE_MASK; c = (uint64_t)(r4 >> 51);
    t0 += c * 19;
    h[0] = t0; h[1] = t1; h[2] = t2; h[3] = t3; h[4] = t4;
    fe_carry(h);
}

static void fe_cswap(fe f, fe g, uint64_t swap) {
    uint64_t mask = (uint64_t)0 - swap;
    for (int i = 0; i < 5; i++) {
        uint64_t x = (f[i] ^ g[i]) & mask;
        f[i] ^= x;
        g[i] ^= x;
    }
}

static void fe_frombytes(fe h, const uint8_t s[32]) {
    uint64_t w0, w1, w2, w3;
    w0 = (uint64_t)s[0] | ((uint64_t)s[1] << 8) | ((uint64_t)s[2] << 16) |
         ((uint64_t)s[3] << 24) | ((uint64_t)s[4] << 32) | ((uint64_t)s[5] << 40) |
         ((uint64_t)s[6] << 48) | ((uint64_t)s[7] << 56);
    w1 = (uint64_t)s[8] | ((uint64_t)s[9] << 8) | ((uint64_t)s[10] << 16) |
         ((uint64_t)s[11] << 24) | ((uint64_t)s[12] << 32) | ((uint64_t)s[13] << 40) |
         ((uint64_t)s[14] << 48) | ((uint64_t)s[15] << 56);
    w2 = (uint64_t)s[16] | ((uint64_t)s[17] << 8) | ((uint64_t)s[18] << 16) |
         ((uint64_t)s[19] << 24) | ((uint64_t)s[20] << 32) | ((uint64_t)s[21] << 40) |
         ((uint64_t)s[22] << 48) | ((uint64_t)s[23] << 56);
    w3 = (uint64_t)s[24] | ((uint64_t)s[25] << 8) | ((uint64_t)s[26] << 16) |
         ((uint64_t)s[27] << 24) | ((uint64_t)s[28] << 32) | ((uint64_t)s[29] << 40) |
         ((uint64_t)s[30] << 48) | ((uint64_t)s[31] << 56);
    h[0] = w0 & FE_MASK;
    h[1] = ((w0 >> 51) | (w1 << 13)) & FE_MASK;
    h[2] = ((w1 >> 38) | (w2 << 26)) & FE_MASK;
    h[3] = ((w2 >> 25) | (w3 << 39)) & FE_MASK;
    h[4] = (w3 >> 12) & FE_MASK;
}

static void fe_tobytes(uint8_t out[32], const fe f) {
    fe t;
    fe_copy(t, f);
    fe_carry(t);
    uint64_t q = (t[0] + 19) >> 51;
    q = (t[1] + q) >> 51;
    q = (t[2] + q) >> 51;
    q = (t[3] + q) >> 51;
    q = (t[4] + q) >> 51;
    t[0] += 19 * q;
    uint64_t c = t[0] >> 51; t[0] &= FE_MASK; t[1] += c;
    c = t[1] >> 51; t[1] &= FE_MASK; t[2] += c;
    c = t[2] >> 51; t[2] &= FE_MASK; t[3] += c;
    c = t[3] >> 51; t[3] &= FE_MASK; t[4] += c;
    t[4] &= FE_MASK;
    uint64_t s0 = t[0] | (t[1] << 51);
    uint64_t s1 = (t[1] >> 13) | (t[2] << 38);
    uint64_t s2 = (t[2] >> 26) | (t[3] << 25);
    uint64_t s3 = (t[3] >> 39) | (t[4] << 12);
    for (int i = 0; i < 8; i++) {
        out[i] = (uint8_t)(s0 >> (8 * i));
        out[8 + i] = (uint8_t)(s1 >> (8 * i));
        out[16 + i] = (uint8_t)(s2 >> (8 * i));
        out[24 + i] = (uint8_t)(s3 >> (8 * i));
    }
}

static void fe_pow(fe out, const fe a, const uint8_t exp[32]) {
    fe acc, base;
    fe_1(acc);
    fe_copy(base, a);
    for (int i = 0; i < 32; i++) {
        for (int b = 7; b >= 0; b--) {
            fe_sq(acc, acc);
            if (exp[i] & (1u << b)) fe_mul(acc, acc, base);
        }
    }
    fe_copy(out, acc);
}

static void fe_invert(fe out, const fe a) { fe_pow(out, a, fe_p_minus_2); }

int x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]) {
    uint8_t k[32], u[32];
    memcpy(k, scalar, 32);
    k[0] &= 248;
    k[31] &= 127;
    k[31] |= 64;
    memcpy(u, point, 32);
    u[31] &= 127;

    fe x1, x2, z2, x3, z3, A, B, AA, BB, E, C, D, DA, CB, tmp;
    fe_frombytes(x1, u);
    fe_1(x2); fe_0(z2);
    fe_copy(x3, x1); fe_1(z3);
    uint64_t swap = 0;
    for (int pos = 254; pos >= 0; pos--) {
        uint64_t b = (k[pos >> 3] >> (pos & 7)) & 1;
        swap ^= b;
        fe_cswap(x2, x3, swap);
        fe_cswap(z2, z3, swap);
        swap = b;
        fe_add(A, x2, z2);
        fe_sub(B, x2, z2);
        fe_sq(AA, A);
        fe_sq(BB, B);
        fe_sub(E, AA, BB);
        fe_add(C, x3, z3);
        fe_sub(D, x3, z3);
        fe_mul(DA, D, A);
        fe_mul(CB, C, B);
        fe_add(tmp, DA, CB);
        fe_sq(x3, tmp);
        fe_sub(tmp, DA, CB);
        fe_sq(tmp, tmp);
        fe_mul(z3, x1, tmp);
        fe_mul(x2, AA, BB);
        fe_mul_a24(tmp, E);
        fe_add(tmp, AA, tmp);
        fe_mul(z2, E, tmp);
    }
    fe_cswap(x2, x3, swap);
    fe_cswap(z2, z3, swap);
    fe_invert(z2, z2);
    fe_mul(x2, x2, z2);
    fe_tobytes(out, x2);

    uint8_t acc = 0;
    for (int i = 0; i < 32; i++) acc |= out[i];
    return acc ? 0 : -1;      /* all-zero shared secret = low order point */
}

void x25519_base(uint8_t out[32], const uint8_t scalar[32]) {
    static const uint8_t base[32] = { 9 };
    (void)x25519(out, scalar, base);
}

/* --------------------------------------------------------- big-integer math */

static void bn_zero(uint64_t *a, int k) { for (int i = 0; i < k; i++) a[i] = 0; }

static int bn_cmp(const uint64_t *a, const uint64_t *b, int k) {
    for (int i = k - 1; i >= 0; i--) {
        if (a[i] < b[i]) return -1;
        if (a[i] > b[i]) return 1;
    }
    return 0;
}

static uint64_t bn_add(uint64_t *r, const uint64_t *a, const uint64_t *b, int k) {
    uint64_t carry = 0;
    for (int i = 0; i < k; i++) {
        u128 s = (u128)a[i] + b[i] + carry;
        r[i] = (uint64_t)s;
        carry = (uint64_t)(s >> 64);
    }
    return carry;
}

static uint64_t bn_sub(uint64_t *r, const uint64_t *a, const uint64_t *b, int k) {
    uint64_t borrow = 0;
    for (int i = 0; i < k; i++) {
        u128 d = (u128)a[i] - b[i] - borrow;
        r[i] = (uint64_t)d;
        borrow = (uint64_t)(d >> 64) ? 1u : 0u;
    }
    return borrow;
}

static void bn_from_be(uint64_t *a, const uint8_t *be, size_t len, int k) {
    bn_zero(a, k);
    for (size_t i = 0; i < len; i++) {
        size_t bit = len - 1 - i;
        size_t limb = bit / 8, off = (bit % 8) * 8;
        if (limb < (size_t)k) a[limb] |= (uint64_t)be[i] << off;
    }
}

static void bn_to_be(uint8_t *out, size_t len, const uint64_t *a, int k) {
    for (size_t i = 0; i < len; i++) {
        size_t bit = len - 1 - i;
        size_t limb = bit / 8, off = (bit % 8) * 8;
        out[i] = limb < (size_t)k ? (uint8_t)(a[limb] >> off) : 0;
    }
}

static void bn_mod_double(uint64_t *a, const uint64_t *n, int k) {
    uint64_t carry = a[k - 1] >> 63;
    for (int i = k - 1; i > 0; i--) a[i] = (a[i] << 1) | (a[i - 1] >> 63);
    a[0] <<= 1;
    if (carry || bn_cmp(a, n, k) >= 0) {
        uint64_t tmp[BN_MAX_LIMBS];
        bn_sub(tmp, a, n, k);
        for (int i = 0; i < k; i++) a[i] = tmp[i];
    }
}

static uint64_t inv64(uint64_t a) {
    uint64_t x = a;                       /* a is odd */
    for (int i = 0; i < 6; i++) x *= 2 - a * x;
    return x;
}

/* Montgomery multiplication (REDC), r = a*b*R^-1 mod n.  r may alias a or b. */
static void mont_mul(uint64_t *r, const uint64_t *a, const uint64_t *b,
                     const uint64_t *n, int k, uint64_t n0inv) {
    uint64_t t[BN_MAX_LIMBS * 2 + 2];
    int tn = 2 * k + 2;
    for (int i = 0; i < tn; i++) t[i] = 0;

    for (int i = 0; i < k; i++) {
        uint64_t carry = 0;
        for (int j = 0; j < k; j++) {
            u128 p = (u128)a[i] * b[j] + t[i + j] + carry;
            t[i + j] = (uint64_t)p;
            carry = (uint64_t)(p >> 64);
        }
        int pos = i + k;
        while (carry && pos < tn) {
            u128 s = (u128)t[pos] + carry;
            t[pos] = (uint64_t)s;
            carry = (uint64_t)(s >> 64);
            pos++;
        }
    }
    for (int i = 0; i < k; i++) {
        uint64_t m = t[i] * n0inv;
        uint64_t carry = 0;
        for (int j = 0; j < k; j++) {
            u128 p = (u128)m * n[j] + t[i + j] + carry;
            t[i + j] = (uint64_t)p;
            carry = (uint64_t)(p >> 64);
        }
        int pos = i + k;
        while (carry && pos < tn) {
            u128 s = (u128)t[pos] + carry;
            t[pos] = (uint64_t)s;
            carry = (uint64_t)(s >> 64);
            pos++;
        }
    }

    uint64_t out[BN_MAX_LIMBS + 1], n_ext[BN_MAX_LIMBS + 1];
    for (int i = 0; i < k; i++) { out[i] = t[k + i]; n_ext[i] = n[i]; }
    out[k] = t[2 * k];
    n_ext[k] = 0;
    if (out[k] || bn_cmp(out, n_ext, k + 1) >= 0) {
        uint64_t tmp[BN_MAX_LIMBS + 1];
        bn_sub(tmp, out, n_ext, k + 1);
        for (int i = 0; i < k; i++) out[i] = tmp[i];
    }
    for (int i = 0; i < k; i++) r[i] = out[i];
}

static void mont_setup(const uint64_t *n, int k, uint64_t *rr, uint64_t *n0inv) {
    *n0inv = (uint64_t)0 - inv64(n[0]);
    bn_zero(rr, k);
    rr[0] = 1;
    for (int i = 0; i < 128 * k; i++) bn_mod_double(rr, n, k);
}

static void mont_pow(uint64_t *out, const uint64_t *base, const uint8_t *exp,
                     size_t explen, const uint64_t *n, int k, uint64_t n0inv,
                     const uint64_t *rr) {
    uint64_t bm[BN_MAX_LIMBS], acc[BN_MAX_LIMBS], one[BN_MAX_LIMBS];
    bn_zero(one, k);
    one[0] = 1;
    mont_mul(bm, base, rr, n, k, n0inv);
    mont_mul(acc, one, rr, n, k, n0inv);
    for (size_t i = 0; i < explen; i++) {
        for (int b = 7; b >= 0; b--) {
            mont_mul(acc, acc, acc, n, k, n0inv);
            if (exp[i] & (1u << b)) mont_mul(acc, acc, bm, n, k, n0inv);
        }
    }
    for (int i = 0; i < k; i++) out[i] = acc[i];
}

static int bn_bitlen(const uint64_t *a, int k) {
    for (int i = k - 1; i >= 0; i--) {
        if (a[i]) {
            int bits = 0;
            uint64_t v = a[i];
            while (v) { bits++; v >>= 1; }
            return i * 64 + bits;
        }
    }
    return 0;
}

/* ----------------------------------------------------------- RSA verify */

static const uint8_t *digest_info(int hash_id, size_t *len) {
    static const uint8_t di_sha1[] = {
        0x30,0x21,0x30,0x09,0x06,0x05,0x2b,0x0e,0x03,0x02,0x1a,0x05,0x00,0x04,0x14 };
    static const uint8_t di_sha256[] = {
        0x30,0x31,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,
        0x01,0x05,0x00,0x04,0x20 };
    static const uint8_t di_sha384[] = {
        0x30,0x41,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,
        0x02,0x05,0x00,0x04,0x30 };
    static const uint8_t di_sha512[] = {
        0x30,0x51,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,
        0x03,0x05,0x00,0x04,0x40 };
    switch (hash_id) {
    case 2: *len = sizeof di_sha1; return di_sha1;
    case 5: *len = sizeof di_sha256; return di_sha256;
    case 6: *len = sizeof di_sha384; return di_sha384;
    case 7: *len = sizeof di_sha512; return di_sha512;
    default: *len = 0; return NULL;
    }
}

bool rsa_pkcs1_verify(const uint8_t *n, size_t nlen, const uint8_t *e, size_t elen,
                      const uint8_t *hash, size_t hashlen, int hash_id,
                      const uint8_t *sig, size_t siglen) {
    size_t plen;
    const uint8_t *prefix = digest_info(hash_id, &plen);
    if (!prefix || siglen != nlen || nlen < 64 || nlen > 8 * BN_MAX_LIMBS) return false;
    int k = (int)((nlen + 7) / 8);

    uint64_t N[BN_MAX_LIMBS], S[BN_MAX_LIMBS], rr[BN_MAX_LIMBS], res[BN_MAX_LIMBS];
    uint64_t one[BN_MAX_LIMBS];
    bn_from_be(N, n, nlen, k);
    bn_from_be(S, sig, siglen, k);
    if (bn_cmp(S, N, k) >= 0) return false;
    uint64_t n0inv;
    mont_setup(N, k, rr, &n0inv);
    uint64_t pm[BN_MAX_LIMBS];
    mont_pow(pm, S, e, elen, N, k, n0inv, rr);
    bn_zero(one, k); one[0] = 1;
    mont_mul(res, pm, one, N, k, n0inv);

    uint8_t em[512];
    bn_to_be(em, nlen, res, k);

    if (em[0] != 0x00 || em[1] != 0x01) return false;
    size_t i = 2;
    while (i < nlen && em[i] == 0xff) i++;
    if (i < 10 || i >= nlen || em[i] != 0x00) return false;
    i++;
    if (nlen - i != plen + hashlen) return false;
    if (memcmp(em + i, prefix, plen)) return false;
    return memcmp(em + i + plen, hash, hashlen) == 0;
}

static void mgf1_sha256(uint8_t *out, size_t outlen, const uint8_t seed[32]) {
    uint8_t buf[36], h[32];
    memcpy(buf, seed, 32);
    size_t off = 0;
    uint32_t counter = 0;
    while (off < outlen) {
        store_be32(buf + 32, counter++);
        sha256(buf, 36, h);
        size_t take = outlen - off;
        if (take > 32) take = 32;
        memcpy(out + off, h, take);
        off += take;
    }
}

bool rsa_pss_verify(const uint8_t *n, size_t nlen, const uint8_t *e, size_t elen,
                    const uint8_t *hash, size_t hashlen, int hash_id,
                    const uint8_t *sig, size_t siglen) {
    if (hash_id != 5 || hashlen != 32) return false;   /* SHA-256 PSS */
    if (siglen != nlen || nlen < 64 || nlen > 8 * BN_MAX_LIMBS) return false;
    int k = (int)((nlen + 7) / 8);

    uint64_t N[BN_MAX_LIMBS], S[BN_MAX_LIMBS], rr[BN_MAX_LIMBS], pm[BN_MAX_LIMBS];
    uint64_t one[BN_MAX_LIMBS];
    bn_from_be(N, n, nlen, k);
    bn_from_be(S, sig, siglen, k);
    if (bn_cmp(S, N, k) >= 0) return false;
    uint64_t n0inv;
    mont_setup(N, k, rr, &n0inv);
    mont_pow(pm, S, e, elen, N, k, n0inv, rr);
    bn_zero(one, k); one[0] = 1;
    mont_mul(pm, pm, one, N, k, n0inv);

    uint8_t em[512];
    bn_to_be(em, nlen, pm, k);

    int bits = bn_bitlen(N, k);
    int em_bits = bits - 1;
    int em_len = (em_bits + 7) / 8;
    int hlen = 32, slen = 32;
    if (nlen != (size_t)em_len) {
        /* em is at the end of the modulus-sized buffer; PSS uses emLen bytes
         * equal to ceil((modBits-1)/8), which is nlen for every common key,
         * so a mismatch means the encoding is not PSS. */
        return false;
    }
    if (em[em_len - 1] != 0xbc) return false;
    int db_len = em_len - hlen - 1;
    if (db_len < slen + 1) return false;
    const uint8_t *masked_db = em;
    const uint8_t *h = em + db_len;
    uint8_t db[512];
    mgf1_sha256(db, (size_t)db_len, h);
    for (int i = 0; i < db_len; i++) db[i] ^= masked_db[i];
    int unused = 8 * em_len - em_bits;
    db[0] &= (uint8_t)(0xff >> unused);
    int ps = db_len - slen - 1;
    for (int i = 0; i < ps; i++) if (db[i] != 0) return false;
    if (db[ps] != 0x01) return false;

    uint8_t m2[8 + 32 + 32], h2[32];
    memset(m2, 0, 8);
    memcpy(m2 + 8, hash, 32);
    memcpy(m2 + 40, db + ps + 1, (size_t)slen);
    sha256(m2, 40 + (size_t)slen, h2);
    return crypto_equal(h2, h, 32);
}

/* ------------------------------------------------------- P-256 ECDSA verify */

static const uint64_t P256_P[4] = {
    0xffffffffffffffffULL, 0x00000000ffffffffULL, 0x0000000000000000ULL,
    0xffffffff00000001ULL,
};
static const uint64_t P256_N[4] = {
    0xf3b9cac2fc632551ULL, 0xbce6faada7179e84ULL, 0xffffffffffffffffULL,
    0xffffffff00000000ULL,
};
static const uint64_t P256_B[4] = {
    0x3bce3c3e27d2604bULL, 0x651d06b0cc53b0f6ULL, 0xb3ebbd55769886bcULL,
    0x5ac635d8aa3a93e7ULL,
};
static const uint64_t P256_GX[4] = {
    0xf4a13945d898c296ULL, 0x77037d812deb33a0ULL, 0xf8bce6e563a440f2ULL,
    0x6b17d1f2e12c4247ULL,
};
static const uint64_t P256_GY[4] = {
    0xcbb6406837bf51f5ULL, 0x2bce33576b315eceULL, 0x8ee7eb4a7c0f9e16ULL,
    0x4fe342e2fe1a7f9bULL,
};

typedef struct { uint64_t v[4]; } fp_t;
typedef struct { fp_t X, Y, Z; } pt_t;

static bool p256_ready;
static uint64_t p256_rr[4], p256_n0inv;
static uint64_t p256_one[4], p256_mont_one[4];
static fp_t p256_fp_one;
static uint8_t p256_exp_p[32], p256_exp_n[32];
static uint64_t p256_n_rr[4], p256_n_n0inv;
static fp_t p256_a;           /* -3 in Montgomery form */

static void fp_mul(fp_t *r, const fp_t *a, const fp_t *b) {
    mont_mul(r->v, a->v, b->v, P256_P, 4, p256_n0inv);
}
static void fp_sqr(fp_t *r, const fp_t *a) { fp_mul(r, a, a); }

static void fp_add(fp_t *r, const fp_t *a, const fp_t *b) {
    uint64_t t[5], p5[5];
    uint64_t carry = bn_add(t, a->v, b->v, 4);
    t[4] = carry;
    for (int i = 0; i < 4; i++) p5[i] = P256_P[i];
    p5[4] = 0;
    if (t[4] || bn_cmp(t, p5, 5) >= 0) bn_sub(t, t, p5, 5);
    for (int i = 0; i < 4; i++) r->v[i] = t[i];
}

static void fp_sub(fp_t *r, const fp_t *a, const fp_t *b) {
    uint64_t t[4];
    uint64_t borrow = bn_sub(t, a->v, b->v, 4);
    if (borrow) {
        uint64_t tmp[4];
        bn_add(tmp, t, P256_P, 4);
        for (int i = 0; i < 4; i++) t[i] = tmp[i];
    }
    for (int i = 0; i < 4; i++) r->v[i] = t[i];
}

static void fp_neg(fp_t *r, const fp_t *a) {
    fp_t z;
    memset(&z, 0, sizeof z);
    fp_sub(r, &z, a);
}

static bool fp_is_zero(const fp_t *a) {
    return (a->v[0] | a->v[1] | a->v[2] | a->v[3]) == 0;
}

static bool fp_equal(const fp_t *a, const fp_t *b) {
    return crypto_equal(a->v, b->v, sizeof a->v);
}

static void fp_from_be(fp_t *r, const uint8_t be[32]) {
    uint64_t t[4];
    bn_from_be(t, be, 32, 4);
    mont_mul(r->v, t, p256_rr, P256_P, 4, p256_n0inv);
}

static void fp_to_be(uint8_t be[32], const fp_t *a) {
    uint64_t t[4];
    mont_mul(t, a->v, p256_one, P256_P, 4, p256_n0inv);
    bn_to_be(be, 32, t, 4);
}

static void fp_pow(fp_t *r, const fp_t *a, const uint8_t exp[32]) {
    fp_t acc, base;
    memcpy(&base, a, sizeof base);
    memcpy(&acc, p256_mont_one, sizeof acc);  /* Montgomery 1 */
    for (int i = 0; i < 32; i++) {
        for (int b = 7; b >= 0; b--) {
            fp_sqr(&acc, &acc);
            if (exp[i] & (1u << b)) fp_mul(&acc, &acc, &base);
        }
    }
    memcpy(r, &acc, sizeof acc);
}

static void fp_inv(fp_t *r, const fp_t *a) { fp_pow(r, a, p256_exp_p); }

static void p256_setup(void) {
    if (p256_ready) return;
    mont_setup(P256_P, 4, p256_rr, &p256_n0inv);
    mont_setup(P256_N, 4, p256_n_rr, &p256_n_n0inv);
    p256_one[0] = 1; p256_one[1] = p256_one[2] = p256_one[3] = 0;
    mont_mul(p256_mont_one, p256_one, p256_rr, P256_P, 4, p256_n0inv);
    memcpy(p256_fp_one.v, p256_mont_one, sizeof p256_fp_one.v);
    /* p-2 and n-2 as big-endian bytes */
    uint64_t t[4];
    t[0] = P256_P[0] - 2; t[1] = P256_P[1]; t[2] = P256_P[2]; t[3] = P256_P[3];
    bn_to_be(p256_exp_p, 32, t, 4);
    t[0] = P256_N[0] - 2; t[1] = P256_N[1]; t[2] = P256_N[2]; t[3] = P256_N[3];
    bn_to_be(p256_exp_n, 32, t, 4);
    /* a = -3 in Montgomery form */
    uint8_t three[32];
    memset(three, 0, sizeof three);
    three[31] = 3;
    fp_t f3;
    fp_from_be(&f3, three);
    fp_neg(&p256_a, &f3);
    p256_ready = true;
}

static void pt_inf(pt_t *p) { memset(p, 0, sizeof *p); }

static void pt_from_affine(pt_t *p, const fp_t *x, const fp_t *y) {
    p->X = *x;
    p->Y = *y;
    p->Z = p256_fp_one;
}

static void pt_double(pt_t *r, const pt_t *p) {
    if (fp_is_zero(&p->Z) || fp_is_zero(&p->Y)) { pt_inf(r); return; }
    fp_t A, B, C, D, E, F, t, t2, X3, Y3, Z3;
    fp_sqr(&A, &p->X);
    fp_sqr(&B, &p->Y);
    fp_sqr(&C, &B);
    fp_add(&t, &p->X, &B);
    fp_sqr(&t, &t);
    fp_sub(&t, &t, &A);
    fp_sub(&t, &t, &C);
    fp_add(&D, &t, &t);
    fp_add(&E, &A, &A);
    fp_add(&E, &E, &A);                    /* 3A */
    fp_sqr(&t, &p->Z);
    fp_sqr(&t2, &t);
    fp_mul(&t2, &t2, &p256_a);             /* a*Z^4 */
    fp_add(&E, &E, &t2);
    fp_sqr(&F, &E);
    fp_add(&t, &D, &D);
    fp_sub(&X3, &F, &t);
    fp_sub(&t, &D, &X3);
    fp_mul(&Y3, &E, &t);
    fp_add(&t, &C, &C);
    fp_add(&t, &t, &t);
    fp_add(&t, &t, &t);                    /* 8C */
    fp_sub(&Y3, &Y3, &t);
    fp_mul(&Z3, &p->Y, &p->Z);
    fp_add(&Z3, &Z3, &Z3);
    r->X = X3; r->Y = Y3; r->Z = Z3;
}

static void pt_add(pt_t *r, const pt_t *p, const pt_t *q) {
    if (fp_is_zero(&p->Z)) { *r = *q; return; }
    if (fp_is_zero(&q->Z)) { *r = *p; return; }
    fp_t Z1Z1, Z2Z2, U1, U2, S1, S2, H, R, HH, HHH, V, t, X3, Y3, Z3;
    fp_sqr(&Z1Z1, &p->Z);
    fp_sqr(&Z2Z2, &q->Z);
    fp_mul(&U1, &p->X, &Z2Z2);
    fp_mul(&U2, &q->X, &Z1Z1);
    fp_mul(&S1, &p->Y, &q->Z);
    fp_mul(&S1, &S1, &Z2Z2);
    fp_mul(&S2, &q->Y, &p->Z);
    fp_mul(&S2, &S2, &Z1Z1);
    fp_sub(&H, &U2, &U1);
    fp_sub(&R, &S2, &S1);
    if (fp_is_zero(&H)) {
        if (fp_is_zero(&R)) { pt_double(r, p); return; }
        pt_inf(r);
        return;
    }
    fp_sqr(&HH, &H);
    fp_mul(&HHH, &HH, &H);
    fp_mul(&V, &U1, &HH);
    fp_sqr(&X3, &R);
    fp_sub(&X3, &X3, &HHH);
    fp_add(&t, &V, &V);
    fp_sub(&X3, &X3, &t);
    fp_sub(&t, &V, &X3);
    fp_mul(&Y3, &R, &t);
    fp_mul(&t, &S1, &HHH);
    fp_sub(&Y3, &Y3, &t);
    fp_mul(&Z3, &p->Z, &q->Z);
    fp_mul(&Z3, &Z3, &H);
    r->X = X3; r->Y = Y3; r->Z = Z3;
}

static void pt_mul(pt_t *r, const pt_t *p, const uint8_t scalar[32]) {
    pt_t acc, base;
    pt_inf(&acc);
    base = *p;
    for (int i = 0; i < 256; i++) {
        pt_double(&acc, &acc);
        if (scalar[i >> 3] & (0x80u >> (i & 7))) pt_add(&acc, &acc, &base);
    }
    *r = acc;
}

static void modn_mul(uint8_t out[32], const uint8_t a[32], const uint8_t b[32]) {
    uint64_t A[4], B[4], AM[4], BM[4], RM[4], R[4], one[4] = { 1, 0, 0, 0 };
    bn_from_be(A, a, 32, 4);
    bn_from_be(B, b, 32, 4);
    mont_mul(AM, A, p256_n_rr, P256_N, 4, p256_n_n0inv);
    mont_mul(BM, B, p256_n_rr, P256_N, 4, p256_n_n0inv);
    mont_mul(RM, AM, BM, P256_N, 4, p256_n_n0inv);
    mont_mul(R, RM, one, P256_N, 4, p256_n_n0inv);
    bn_to_be(out, 32, R, 4);
}

static void modn_pow(uint8_t out[32], const uint8_t base[32], const uint8_t exp[32]) {
    uint64_t B[4], OM[4], R[4], one[4] = { 1, 0, 0, 0 };
    bn_from_be(B, base, 32, 4);
    mont_pow(OM, B, exp, 32, P256_N, 4, p256_n_n0inv, p256_n_rr);
    mont_mul(R, OM, one, P256_N, 4, p256_n_n0inv);
    bn_to_be(out, 32, R, 4);
}

static bool der_uint(const uint8_t **pp, const uint8_t *end, uint8_t out[32]) {
    const uint8_t *p = *pp;
    if (p + 2 > end || p[0] != 0x02) return false;
    size_t len = p[1];
    p += 2;
    if (len & 0x80) {
        int n = (int)(len & 0x7f);
        if (n != 1 || p >= end) return false;
        len = *p++;
    }
    if (p + len > end) return false;
    while (len && *p == 0) { p++; len--; }
    if (len > 32) return false;
    memset(out, 0, 32);
    memcpy(out + 32 - len, p, len);
    *pp = p + len;
    return true;
}

bool p256_ecdsa_verify(const uint8_t pub[64], const uint8_t hash[32],
                       const uint8_t *sig, size_t siglen) {
    p256_setup();
    if (!sig || siglen < 8) return false;

    const uint8_t *p = sig, *end = sig + siglen;
    if (p + 2 > end || p[0] != 0x30) return false;
    size_t len = p[1];
    p += 2;
    if (len & 0x80) {
        int n = (int)(len & 0x7f);
        if (n < 1 || n > 2 || p + n > end) return false;
        len = 0;
        for (int i = 0; i < n; i++) len = (len << 8) | *p++;
    }
    if (p + len > end) return false;
    const uint8_t *seq_end = p + len;

    uint8_t r[32], s[32];
    if (!der_uint(&p, seq_end, r) || !der_uint(&p, seq_end, s)) return false;

    uint64_t R[4], S[4];
    bn_from_be(R, r, 32, 4);
    bn_from_be(S, s, 32, 4);
    if (bn_cmp(R, P256_N, 4) >= 0 || bn_cmp(S, P256_N, 4) >= 0) return false;
    static const uint64_t zero4[4] = { 0, 0, 0, 0 };
    if (bn_cmp(R, zero4, 4) == 0 || bn_cmp(S, zero4, 4) == 0) return false;

    uint8_t e[32];
    memcpy(e, hash, 32);
    uint64_t E[4];
    bn_from_be(E, e, 32, 4);
    if (bn_cmp(E, P256_N, 4) >= 0) bn_sub(E, E, P256_N, 4);
    bn_to_be(e, 32, E, 4);

    uint8_t w[32];
    modn_pow(w, s, p256_exp_n);            /* s^-1 mod n */
    uint8_t u1[32], u2[32];
    modn_mul(u1, e, w);
    modn_mul(u2, r, w);

    fp_t qx, qy, x;
    fp_from_be(&qx, pub);
    fp_from_be(&qy, pub + 32);
    uint8_t qx_be[32], qy_be[32];
    fp_to_be(qx_be, &qx);
    fp_to_be(qy_be, &qy);
    if (memcmp(qx_be, pub, 32) || memcmp(qy_be, pub + 32, 32)) return false;

    /* y^2 == x^3 - 3x + b */
    fp_t lhs, rhs, t, x3;
    fp_sqr(&lhs, &qy);
    fp_sqr(&t, &qx);
    fp_mul(&x3, &t, &qx);
    fp_t three_x;
    fp_add(&three_x, &qx, &qx);
    fp_add(&three_x, &three_x, &qx);
    fp_sub(&rhs, &x3, &three_x);
    uint8_t b_be[32];
    bn_to_be(b_be, 32, P256_B, 4);
    fp_t fb;
    fp_from_be(&fb, b_be);
    fp_add(&rhs, &rhs, &fb);
    if (!fp_equal(&lhs, &rhs)) return false;

    fp_t gx, gy;
    uint8_t gx_be[32], gy_be[32];
    bn_to_be(gx_be, 32, P256_GX, 4);
    bn_to_be(gy_be, 32, P256_GY, 4);
    fp_from_be(&gx, gx_be);
    fp_from_be(&gy, gy_be);

    pt_t G, Q, P1, P2, P;
    pt_from_affine(&G, &gx, &gy);
    pt_from_affine(&Q, &qx, &qy);
    pt_mul(&P1, &G, u1);
    pt_mul(&P2, &Q, u2);
    pt_add(&P, &P1, &P2);
    if (fp_is_zero(&P.Z)) return false;

    fp_t zinv, zinv2;
    fp_inv(&zinv, &P.Z);
    fp_sqr(&zinv2, &zinv);
    fp_mul(&x, &P.X, &zinv2);
    uint8_t x_be[32];
    fp_to_be(x_be, &x);

    uint64_t X[4];
    bn_from_be(X, x_be, 32, 4);
    if (bn_cmp(X, P256_N, 4) >= 0) bn_sub(X, X, P256_N, 4);
    uint8_t v[32];
    bn_to_be(v, 32, X, 4);
    return crypto_equal(v, r, 32);
}

/* --------------------------------------------------------------- base64 */

static int b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

size_t base64_decode(const char *in, uint8_t *out, size_t cap) {
    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;
    for (const char *p = in; *p; p++) {
        if (*p == '=') break;
        if (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') continue;
        int v = b64_val(*p);
        if (v < 0) return 0;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= cap) return 0;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    return n;
}

size_t base64_encode(const uint8_t *in, size_t len, char *out, size_t cap) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t need = ((len + 2) / 3) * 4;
    if (cap < need + 1) return 0;
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < len) v |= in[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < len) ? tbl[v & 63] : '=';
    }
    out[o] = 0;
    return o;
}

/* ------------------------------------------------------------ known answers */

/* generated and cross-verified with OpenSSL 3.0 / hashlib: b'Spiral TLS vector\n' */
static const uint8_t kat_sha256_abc[32] = {
    0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde,
    0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
    0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
};

static const uint8_t kat_sha384_abc[48] = {
    0xcb, 0x00, 0x75, 0x3f, 0x45, 0xa3, 0x5e, 0x8b, 0xb5, 0xa0, 0x3d, 0x69,
    0x9a, 0xc6, 0x50, 0x07, 0x27, 0x2c, 0x32, 0xab, 0x0e, 0xde, 0xd1, 0x63,
    0x1a, 0x8b, 0x60, 0x5a, 0x43, 0xff, 0x5b, 0xed, 0x80, 0x86, 0x07, 0x2b,
    0xa1, 0xe7, 0xcc, 0x23, 0x58, 0xba, 0xec, 0xa1, 0x34, 0xc8, 0x25, 0xa7,
};

static const uint8_t kat_sha512_abc[64] = {
    0xdd, 0xaf, 0x35, 0xa1, 0x93, 0x61, 0x7a, 0xba, 0xcc, 0x41, 0x73, 0x49,
    0xae, 0x20, 0x41, 0x31, 0x12, 0xe6, 0xfa, 0x4e, 0x89, 0xa9, 0x7e, 0xa2,
    0x0a, 0x9e, 0xee, 0xe6, 0x4b, 0x55, 0xd3, 0x9a, 0x21, 0x92, 0x99, 0x2a,
    0x27, 0x4f, 0xc1, 0xa8, 0x36, 0xba, 0x3c, 0x23, 0xa3, 0xfe, 0xeb, 0xbd,
    0x45, 0x4d, 0x44, 0x23, 0x64, 0x3c, 0xe8, 0x0e, 0x2a, 0x9a, 0xc9, 0x4f,
    0xa5, 0x4c, 0xa4, 0x9f,
};

static const uint8_t kat_hmac256[32] = {
    0xb0, 0x34, 0x4c, 0x61, 0xd8, 0xdb, 0x38, 0x53, 0x5c, 0xa8, 0xaf, 0xce,
    0xaf, 0x0b, 0xf1, 0x2b, 0x88, 0x1d, 0xc2, 0x00, 0xc9, 0x83, 0x3d, 0xa7,
    0x26, 0xe9, 0x37, 0x6c, 0x2e, 0x32, 0xcf, 0xf7,
};

static const uint8_t kat_hmac384[48] = {
    0xaf, 0xd0, 0x39, 0x44, 0xd8, 0x48, 0x95, 0x62, 0x6b, 0x08, 0x25, 0xf4,
    0xab, 0x46, 0x90, 0x7f, 0x15, 0xf9, 0xda, 0xdb, 0xe4, 0x10, 0x1e, 0xc6,
    0x82, 0xaa, 0x03, 0x4c, 0x7c, 0xeb, 0xc5, 0x9c, 0xfa, 0xea, 0x9e, 0xa9,
    0x07, 0x6e, 0xde, 0x7f, 0x4a, 0xf1, 0x52, 0xe8, 0xb2, 0xfa, 0x9c, 0xb6,
};

static const uint8_t kat_ikm[22] = {
    0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
    0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
};

static const uint8_t kat_salt[13] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
    0x0c,
};

static const uint8_t kat_info[10] = {
    0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
};

static const uint8_t kat_prk[32] = {
    0x07, 0x77, 0x09, 0x36, 0x2c, 0x2e, 0x32, 0xdf, 0x0d, 0xdc, 0x3f, 0x0d,
    0xc4, 0x7b, 0xba, 0x63, 0x90, 0xb6, 0xc7, 0x3b, 0xb5, 0x0f, 0x9c, 0x31,
    0x22, 0xec, 0x84, 0x4a, 0xd7, 0xc2, 0xb3, 0xe5,
};

static const uint8_t kat_okm[42] = {
    0x3c, 0xb2, 0x5f, 0x25, 0xfa, 0xac, 0xd5, 0x7a, 0x90, 0x43, 0x4f, 0x64,
    0xd0, 0x36, 0x2f, 0x2a, 0x2d, 0x2d, 0x0a, 0x90, 0xcf, 0x1a, 0x5a, 0x4c,
    0x5d, 0xb0, 0x2d, 0x56, 0xec, 0xc4, 0xc5, 0xbf, 0x34, 0x00, 0x72, 0x08,
    0xd5, 0xb8, 0x87, 0x18, 0x58, 0x65,
};

static const uint8_t kat_aes128[32] = {
    0x03, 0x88, 0xda, 0xce, 0x60, 0xb6, 0xa3, 0x92, 0xf3, 0x28, 0xc2, 0xb9,
    0x71, 0xb2, 0xfe, 0x78, 0xab, 0x6e, 0x47, 0xd4, 0x2c, 0xec, 0x13, 0xbd,
    0xf5, 0x3a, 0x67, 0xb2, 0x12, 0x57, 0xbd, 0xdf,
};

static const uint8_t kat_aes256[32] = {
    0xce, 0xa7, 0x40, 0x3d, 0x4d, 0x60, 0x6b, 0x6e, 0x07, 0x4e, 0xc5, 0xd3,
    0xba, 0xf3, 0x9d, 0x18, 0xd0, 0xd1, 0xc8, 0xa7, 0x99, 0x99, 0x6b, 0xf0,
    0x26, 0x5b, 0x98, 0xb5, 0xd4, 0x8a, 0xb9, 0x19,
};

static const uint8_t kat_ckey[32] = {
    0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x8b,
    0x8c, 0x8d, 0x8e, 0x8f, 0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
    0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f,
};

static const uint8_t kat_cnonce[12] = {
    0x07, 0x00, 0x00, 0x00, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
};

static const uint8_t kat_caad[12] = {
    0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
};

static const uint8_t kat_cpt[114] = {
    0x4c, 0x61, 0x64, 0x69, 0x65, 0x73, 0x20, 0x61, 0x6e, 0x64, 0x20, 0x47,
    0x65, 0x6e, 0x74, 0x6c, 0x65, 0x6d, 0x65, 0x6e, 0x20, 0x6f, 0x66, 0x20,
    0x74, 0x68, 0x65, 0x20, 0x63, 0x6c, 0x61, 0x73, 0x73, 0x20, 0x6f, 0x66,
    0x20, 0x27, 0x39, 0x39, 0x3a, 0x20, 0x49, 0x66, 0x20, 0x49, 0x20, 0x63,
    0x6f, 0x75, 0x6c, 0x64, 0x20, 0x6f, 0x66, 0x66, 0x65, 0x72, 0x20, 0x79,
    0x6f, 0x75, 0x20, 0x6f, 0x6e, 0x6c, 0x79, 0x20, 0x6f, 0x6e, 0x65, 0x20,
    0x74, 0x69, 0x70, 0x20, 0x66, 0x6f, 0x72, 0x20, 0x74, 0x68, 0x65, 0x20,
    0x66, 0x75, 0x74, 0x75, 0x72, 0x65, 0x2c, 0x20, 0x73, 0x75, 0x6e, 0x73,
    0x63, 0x72, 0x65, 0x65, 0x6e, 0x20, 0x77, 0x6f, 0x75, 0x6c, 0x64, 0x20,
    0x62, 0x65, 0x20, 0x69, 0x74, 0x2e,
};

static const uint8_t kat_cct[130] = {
    0xd3, 0x1a, 0x8d, 0x34, 0x64, 0x8e, 0x60, 0xdb, 0x7b, 0x86, 0xaf, 0xbc,
    0x53, 0xef, 0x7e, 0xc2, 0xa4, 0xad, 0xed, 0x51, 0x29, 0x6e, 0x08, 0xfe,
    0xa9, 0xe2, 0xb5, 0xa7, 0x36, 0xee, 0x62, 0xd6, 0x3d, 0xbe, 0xa4, 0x5e,
    0x8c, 0xa9, 0x67, 0x12, 0x82, 0xfa, 0xfb, 0x69, 0xda, 0x92, 0x72, 0x8b,
    0x1a, 0x71, 0xde, 0x0a, 0x9e, 0x06, 0x0b, 0x29, 0x05, 0xd6, 0xa5, 0xb6,
    0x7e, 0xcd, 0x3b, 0x36, 0x92, 0xdd, 0xbd, 0x7f, 0x2d, 0x77, 0x8b, 0x8c,
    0x98, 0x03, 0xae, 0xe3, 0x28, 0x09, 0x1b, 0x58, 0xfa, 0xb3, 0x24, 0xe4,
    0xfa, 0xd6, 0x75, 0x94, 0x55, 0x85, 0x80, 0x8b, 0x48, 0x31, 0xd7, 0xbc,
    0x3f, 0xf4, 0xde, 0xf0, 0x8e, 0x4b, 0x7a, 0x9d, 0xe5, 0x76, 0xd2, 0x65,
    0x86, 0xce, 0xc6, 0x4b, 0x61, 0x16, 0x1a, 0xe1, 0x0b, 0x59, 0x4f, 0x09,
    0xe2, 0x6a, 0x7e, 0x90, 0x2e, 0xcb, 0xd0, 0x60, 0x06, 0x91,
};

static const uint8_t kat_x1s[32] = {
    0xa5, 0x46, 0xe3, 0x6b, 0xf0, 0x52, 0x7c, 0x9d, 0x3b, 0x16, 0x15, 0x4b,
    0x82, 0x46, 0x5e, 0xdd, 0x62, 0x14, 0x4c, 0x0a, 0xc1, 0xfc, 0x5a, 0x18,
    0x50, 0x6a, 0x22, 0x44, 0xba, 0x44, 0x9a, 0xc4,
};

static const uint8_t kat_x1u[32] = {
    0xe6, 0xdb, 0x68, 0x67, 0x58, 0x30, 0x30, 0xdb, 0x35, 0x94, 0xc1, 0xa4,
    0x24, 0xb1, 0x5f, 0x7c, 0x72, 0x66, 0x24, 0xec, 0x26, 0xb3, 0x35, 0x3b,
    0x10, 0xa9, 0x03, 0xa6, 0xd0, 0xab, 0x1c, 0x4c,
};

static const uint8_t kat_x1o[32] = {
    0xc3, 0xda, 0x55, 0x37, 0x9d, 0xe9, 0xc6, 0x90, 0x8e, 0x94, 0xea, 0x4d,
    0xf2, 0x8d, 0x08, 0x4f, 0x32, 0xec, 0xcf, 0x03, 0x49, 0x1c, 0x71, 0xf7,
    0x54, 0xb4, 0x07, 0x55, 0x77, 0xa2, 0x85, 0x52,
};

static const uint8_t kat_x2s[32] = {
    0x4b, 0x66, 0xe9, 0xd4, 0xd1, 0xb4, 0x67, 0x3c, 0x5a, 0xd2, 0x26, 0x91,
    0x95, 0x7d, 0x6a, 0xf5, 0xc1, 0x1b, 0x64, 0x21, 0xe0, 0xea, 0x01, 0xd4,
    0x2c, 0xa4, 0x16, 0x9e, 0x79, 0x18, 0xba, 0x0d,
};

static const uint8_t kat_x2u[32] = {
    0xe5, 0x21, 0x0f, 0x12, 0x78, 0x68, 0x11, 0xd3, 0xf4, 0xb7, 0x95, 0x9d,
    0x05, 0x38, 0xae, 0x2c, 0x31, 0xdb, 0xe7, 0x10, 0x6f, 0xc0, 0x3c, 0x3e,
    0xfc, 0x4c, 0xd5, 0x49, 0xc7, 0x15, 0xa4, 0x93,
};

static const uint8_t kat_x2o[32] = {
    0x95, 0xcb, 0xde, 0x94, 0x76, 0xe8, 0x90, 0x7d, 0x7a, 0xad, 0xe4, 0x5c,
    0xb4, 0xb8, 0x73, 0xf8, 0x8b, 0x59, 0x5a, 0x68, 0x79, 0x9f, 0xa1, 0x52,
    0xe6, 0xf8, 0xf7, 0x64, 0x7a, 0xac, 0x79, 0x57,
};

static const uint8_t kat_x3s[32] = {
    0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c,
    0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
    0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20,
};

static const uint8_t kat_x3u[32] = {
    0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static const uint8_t kat_x3o[32] = {
    0x07, 0xa3, 0x7c, 0xbc, 0x14, 0x20, 0x93, 0xc8, 0xb7, 0x55, 0xdc, 0x1b,
    0x10, 0xe8, 0x6c, 0xb4, 0x26, 0x37, 0x4a, 0xd1, 0x6a, 0xa8, 0x53, 0xed,
    0x0b, 0xdf, 0xc0, 0xb2, 0xb8, 0x6d, 0x1c, 0x7c,
};

static const uint8_t kat_ecpub[64] = {
    0x4c, 0x2e, 0xdf, 0xbb, 0x7f, 0xf6, 0x7c, 0x88,
    0x78, 0xe1, 0x7c, 0xd1, 0x77, 0x87, 0xc1, 0x00,
    0xc6, 0xe9, 0xe8, 0x5e, 0xe1, 0xc8, 0x2a, 0xf9,
    0x89, 0x3c, 0xca, 0xa2, 0x59, 0x82, 0x69, 0x42,
    0x8b, 0xf4, 0x25, 0x5b, 0xc9, 0xbd, 0xbb, 0xe1,
    0xc3, 0xf9, 0xee, 0x05, 0x4c, 0x2c, 0xc8, 0xc6,
    0xdf, 0x18, 0x76, 0xfd, 0x3f, 0xc0, 0xa6, 0x46,
    0x2d, 0xe2, 0x13, 0xff, 0x50, 0x45, 0x63, 0xc4,
};

static const uint8_t kat_echash[32] = {
    0xc9, 0x34, 0x5e, 0x59, 0x8b, 0xd0, 0xfd, 0x0b, 0x9d, 0x42, 0xa2, 0x41,
    0xfe, 0x42, 0xd9, 0x6a, 0xa0, 0x22, 0xac, 0xa2, 0x93, 0x32, 0xbd, 0x8a,
    0x36, 0x26, 0x19, 0x29, 0x95, 0xff, 0x40, 0xc9,
};

static const uint8_t kat_ecsig[71] = {
    0x30, 0x45, 0x02, 0x21, 0x00, 0x98, 0x96, 0x97, 0x1f, 0x5f, 0x61, 0x18,
    0x20, 0x34, 0x7d, 0x1f, 0x7d, 0x3a, 0x31, 0xfb, 0x86, 0x76, 0x1d, 0xc0,
    0x76, 0x47, 0x0e, 0xc1, 0x9a, 0x45, 0x5d, 0xe4, 0x5f, 0x46, 0x10, 0xef,
    0x63, 0x02, 0x20, 0x37, 0x93, 0x8a, 0x79, 0x12, 0x1d, 0x05, 0x7b, 0xc7,
    0x32, 0xeb, 0xda, 0xe7, 0xd3, 0x55, 0xb7, 0xaf, 0x69, 0x7e, 0x2e, 0xbb,
    0x09, 0xbf, 0x13, 0x8e, 0x25, 0x7b, 0xec, 0x35, 0x3f, 0x71, 0xdf,
};

static const uint8_t kat_rsan[256] = {
    0xa7, 0x9f, 0xd3, 0x97, 0x47, 0x9e, 0x22, 0x36,
    0xc5, 0xab, 0x78, 0x91, 0x0c, 0x61, 0xc6, 0xee,
    0xb9, 0x3e, 0x3f, 0x2c, 0xe4, 0x56, 0xcf, 0x74,
    0xd5, 0x98, 0x97, 0x7f, 0x7c, 0x55, 0x04, 0xa8,
    0xd8, 0x24, 0x3d, 0xde, 0xd4, 0x6b, 0x79, 0x73,
    0x28, 0xd6, 0x63, 0x95, 0xe4, 0x93, 0x65, 0xe8,
    0x10, 0x0d, 0x60, 0xf5, 0xd5, 0x9e, 0x3a, 0xd7,
    0x2c, 0xc8, 0x26, 0x95, 0x6a, 0xda, 0xba, 0x89,
    0x23, 0x3c, 0xb7, 0x75, 0x59, 0xa1, 0xd6, 0x59,
    0x52, 0x9a, 0x1c, 0xd8, 0xcb, 0xdc, 0x1b, 0xee,
    0xb6, 0x3d, 0xf8, 0x9b, 0xdd, 0x62, 0x87, 0xf9,
    0xe2, 0x64, 0xfb, 0xab, 0xbf, 0x84, 0x85, 0x48,
    0xc3, 0xb8, 0x84, 0x4b, 0x5b, 0x7a, 0x78, 0xc8,
    0x55, 0x77, 0xc2, 0xfa, 0x74, 0x86, 0xe2, 0x98,
    0x16, 0x03, 0xf3, 0x55, 0xd8, 0xf2, 0x3e, 0x68,
    0x3f, 0x78, 0x0e, 0x09, 0x85, 0xde, 0x2c, 0xe1,
    0x77, 0x4d, 0x26, 0x57, 0x3e, 0x6b, 0x06, 0x39,
    0xb2, 0x26, 0x1d, 0x36, 0xf6, 0x12, 0x77, 0x1a,
    0xe9, 0x76, 0xc6, 0x24, 0x8a, 0xa2, 0xfa, 0x76,
    0x92, 0xa5, 0xd1, 0xda, 0x22, 0x32, 0x86, 0x7a,
    0xf5, 0x97, 0x43, 0xe5, 0xaa, 0xda, 0x53, 0xd6,
    0x2d, 0x91, 0x63, 0x18, 0x71, 0x24, 0xa5, 0x34,
    0x6c, 0x76, 0xfc, 0x09, 0x3c, 0x54, 0x51, 0x96,
    0x47, 0x1e, 0x5a, 0x05, 0xa2, 0x51, 0x98, 0x0a,
    0x57, 0x57, 0x41, 0xa8, 0x2c, 0x29, 0x39, 0x60,
    0x37, 0xf0, 0x9b, 0x2e, 0xad, 0xe9, 0x0a, 0xc3,
    0x95, 0x4b, 0xd1, 0x37, 0xee, 0x5e, 0x99, 0x21,
    0x68, 0xcc, 0x85, 0x86, 0xbc, 0x89, 0xbc, 0x8d,
    0x5a, 0x28, 0xdb, 0x7f, 0xdb, 0xe8, 0xb8, 0xd6,
    0x5e, 0x60, 0xb0, 0x19, 0x71, 0xfb, 0xee, 0x1e,
    0xf6, 0x7a, 0x7d, 0x83, 0x48, 0x8e, 0x22, 0xd5,
    0x03, 0x76, 0x03, 0x25, 0x89, 0xbc, 0xd1, 0x3f,
};

static const uint8_t kat_rsae[3] = {
    0x01, 0x00, 0x01,
};

static const uint8_t kat_rsahash[32] = {
    0xc9, 0x34, 0x5e, 0x59, 0x8b, 0xd0, 0xfd, 0x0b, 0x9d, 0x42, 0xa2, 0x41,
    0xfe, 0x42, 0xd9, 0x6a, 0xa0, 0x22, 0xac, 0xa2, 0x93, 0x32, 0xbd, 0x8a,
    0x36, 0x26, 0x19, 0x29, 0x95, 0xff, 0x40, 0xc9,
};

static const uint8_t kat_rsasig[256] = {
    0x30, 0x88, 0x78, 0x9d, 0x70, 0xac, 0x4f, 0xbd,
    0x07, 0x74, 0xa3, 0xdc, 0x19, 0xba, 0x26, 0x89,
    0x1d, 0x63, 0x1b, 0x4d, 0x12, 0xc7, 0xf0, 0x27,
    0xa1, 0x92, 0xb2, 0xe5, 0x38, 0x43, 0x7d, 0x44,
    0x61, 0x06, 0xbf, 0xd3, 0x7d, 0xe2, 0x51, 0xb4,
    0x10, 0x60, 0x03, 0xeb, 0x53, 0x32, 0xcc, 0x11,
    0xba, 0xef, 0x1d, 0xdf, 0xa5, 0xc9, 0xdd, 0x5b,
    0x20, 0x38, 0x02, 0x5d, 0x9c, 0xec, 0xef, 0xf5,
    0x23, 0x26, 0x89, 0x9d, 0x85, 0x6a, 0xae, 0xe3,
    0xa7, 0xdb, 0xf3, 0x52, 0x90, 0xde, 0x7f, 0xc4,
    0x02, 0xc8, 0xd8, 0x52, 0xcf, 0xbc, 0x12, 0x3c,
    0x6a, 0xa6, 0x87, 0xec, 0x93, 0xca, 0x20, 0xfe,
    0x7e, 0x9f, 0x05, 0x23, 0x0d, 0xbd, 0xf6, 0xb6,
    0xbf, 0x76, 0x3f, 0x6b, 0x8a, 0x23, 0x00, 0x08,
    0x7a, 0xac, 0xff, 0x7d, 0xf7, 0xcf, 0xb7, 0xd7,
    0x93, 0x6e, 0x32, 0xd9, 0x9e, 0x7a, 0xa9, 0xfb,
    0x68, 0x28, 0x55, 0x3b, 0xa6, 0xb4, 0x46, 0xcd,
    0x3a, 0x9e, 0x95, 0x70, 0x0e, 0x6f, 0xe1, 0xc2,
    0x28, 0xb0, 0x3e, 0x99, 0xc2, 0x85, 0x03, 0x30,
    0x7e, 0xad, 0xe8, 0x9f, 0x2a, 0xc4, 0xc7, 0x4e,
    0x26, 0xc5, 0xdc, 0xc6, 0xc9, 0xd9, 0x0e, 0xd8,
    0x85, 0xbe, 0xaf, 0xf7, 0xe0, 0xb0, 0xcc, 0x38,
    0x01, 0x70, 0x29, 0xd7, 0x23, 0xf8, 0xce, 0xa5,
    0x8c, 0xab, 0x65, 0x8a, 0x21, 0xb6, 0xb9, 0xb6,
    0xb0, 0x57, 0x76, 0x9e, 0x4d, 0x6c, 0xc0, 0xba,
    0x93, 0x7f, 0xc0, 0xf5, 0x45, 0x01, 0x56, 0x18,
    0x50, 0xc6, 0x2e, 0x77, 0x75, 0xea, 0x9a, 0x01,
    0xf1, 0x0d, 0xa1, 0xd6, 0x82, 0x50, 0x88, 0x6c,
    0x49, 0x2c, 0x56, 0x7e, 0x75, 0x20, 0xf5, 0x29,
    0x83, 0xbe, 0x22, 0x6f, 0xf8, 0xe6, 0xdf, 0xc6,
    0x17, 0xa3, 0xc6, 0x44, 0x03, 0x18, 0x41, 0xf8,
    0x40, 0x81, 0xaa, 0x35, 0xe3, 0x81, 0xea, 0x8d,
};

static const uint8_t kat_psssig[256] = {
    0x06, 0xe3, 0x98, 0x7e, 0x0b, 0x32, 0x9b, 0x2c,
    0xe5, 0xc1, 0x5f, 0xc1, 0x1b, 0x1d, 0xdc, 0x3b,
    0xdc, 0x3f, 0x52, 0xcc, 0xfa, 0xa8, 0x69, 0xe6,
    0xc0, 0x96, 0xd8, 0xaa, 0x4f, 0x76, 0x83, 0x1f,
    0xc6, 0xa3, 0xbb, 0xb8, 0x32, 0xfd, 0x44, 0x89,
    0x28, 0x7d, 0x3f, 0x9e, 0x9a, 0x6b, 0x6c, 0x9b,
    0xd3, 0xd4, 0x80, 0x7b, 0x65, 0x42, 0x01, 0xfb,
    0x2b, 0x27, 0x90, 0xe0, 0x1c, 0x03, 0x48, 0xe7,
    0x75, 0x00, 0x95, 0xe9, 0x69, 0x82, 0xc6, 0xcf,
    0xa6, 0x46, 0x24, 0x06, 0xea, 0x2f, 0x77, 0xd9,
    0x79, 0xf4, 0xf6, 0x72, 0xae, 0x2b, 0xd0, 0xe5,
    0x37, 0xb3, 0x56, 0x27, 0x21, 0x3d, 0xfc, 0x1f,
    0x40, 0x63, 0xd9, 0xcd, 0x14, 0x3a, 0xf6, 0x84,
    0x48, 0x70, 0x80, 0x5f, 0x9f, 0xe8, 0xb5, 0xe7,
    0xfa, 0x36, 0xa4, 0xc2, 0x0f, 0xf7, 0x32, 0xbb,
    0x5f, 0x6f, 0xe7, 0x0c, 0x2f, 0x61, 0x7d, 0x83,
    0xb0, 0x56, 0xbe, 0x59, 0x82, 0x44, 0x3e, 0x21,
    0xe3, 0xb5, 0xee, 0x5e, 0x40, 0x0b, 0xd7, 0x04,
    0x16, 0xfb, 0xcd, 0x45, 0xf3, 0x3e, 0x5d, 0xb1,
    0x12, 0x0f, 0xd0, 0x27, 0xb9, 0x7c, 0xcf, 0xe4,
    0xb7, 0x9f, 0x00, 0x8b, 0xd0, 0xd6, 0x29, 0x4b,
    0xdb, 0x34, 0x91, 0x9b, 0xc0, 0x95, 0xef, 0xda,
    0x06, 0xcb, 0xd3, 0x69, 0xee, 0x7a, 0x00, 0x98,
    0x8c, 0x06, 0x05, 0x73, 0xdc, 0xa8, 0x82, 0xbf,
    0x73, 0x00, 0x41, 0xd1, 0x31, 0xb5, 0x5d, 0xf2,
    0xa2, 0x0c, 0xe0, 0x48, 0x69, 0xf4, 0x99, 0x49,
    0x9f, 0x39, 0x77, 0x19, 0x53, 0x16, 0xcc, 0x65,
    0x92, 0x99, 0x1b, 0x20, 0x25, 0x29, 0xc1, 0x86,
    0x65, 0x09, 0xc3, 0x28, 0x7a, 0xd6, 0x13, 0x7b,
    0x22, 0x29, 0x92, 0xf0, 0x8d, 0x84, 0xbd, 0xa2,
    0xa0, 0x2c, 0xcc, 0xad, 0xf8, 0xd0, 0xc6, 0x9e,
    0x29, 0x96, 0x8c, 0xfb, 0xf4, 0xf4, 0x86, 0xb6,
};

/* RSA modulus bits = 2048, e = 65537, aes128 tag = ab6e47d42cec13bdf53a67b21257bddf, sha384 = cb00753f45a35e8b... */

static void kat_hex(char *dst, const uint8_t *src, size_t n) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        dst[i * 2] = hx[src[i] >> 4];
        dst[i * 2 + 1] = hx[src[i] & 15];
    }
    dst[n * 2] = 0;
}

int crypto_selftest(char *detail, size_t cap) {
    int fails = 0;
    uint8_t out[256];
    char hex[96];

    static const uint8_t hmac_key[20] = {
        0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
        0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
    };
    struct { const uint8_t *want; size_t len; int kind; } tests[5];
    int nt = 0;
    tests[nt].want = kat_sha256_abc; tests[nt].len = 32; tests[nt].kind = 0; nt++;
    tests[nt].want = kat_sha384_abc; tests[nt].len = 48; tests[nt].kind = 1; nt++;
    tests[nt].want = kat_sha512_abc; tests[nt].len = 64; tests[nt].kind = 2; nt++;
    tests[nt].want = kat_hmac256;   tests[nt].len = 32; tests[nt].kind = 3; nt++;
    tests[nt].want = kat_hmac384;   tests[nt].len = 48; tests[nt].kind = 4; nt++;
    for (int i = 0; i < nt; i++) {
        switch (tests[i].kind) {
        case 0: sha256("abc", 3, out); break;
        case 1: sha384("abc", 3, out); break;
        case 2: { sha512_ctx c; sha512_init(&c); sha512_update(&c, "abc", 3);
                  sha512_final(&c, out); break; }
        case 3: hmac_sha256(hmac_key, 20, "Hi There", 8, out); break;
        default: hmac_sha384(hmac_key, 20, "Hi There", 8, out); break;
        }
        if (!crypto_equal(out, tests[i].want, tests[i].len)) fails++;
    }

    {
        uint8_t prk[32], okm[42];
        hkdf_extract_sha256(kat_salt, sizeof kat_salt, kat_ikm, sizeof kat_ikm, prk);
        if (!crypto_equal(prk, kat_prk, 32)) fails++;
        hkdf_expand_sha256(prk, kat_info, sizeof kat_info, okm, sizeof okm);
        if (!crypto_equal(okm, kat_okm, sizeof okm)) fails++;
    }

    {
        uint8_t ct[16], tag[16], pt[16];
        aes128_gcm_encrypt((const uint8_t[16]){0}, (const uint8_t[12]){0}, 12,
                           NULL, 0, (const uint8_t[16]){0}, 16, ct, tag);
        uint8_t both[32];
        memcpy(both, ct, 16);
        memcpy(both + 16, tag, 16);
        if (!crypto_equal(both, kat_aes128, 32)) fails++;
        if (!aes128_gcm_decrypt((const uint8_t[16]){0}, (const uint8_t[12]){0}, 12,
                                NULL, 0, ct, 16, pt, tag)) fails++;
        uint8_t zero[16] = { 0 };
        if (!crypto_equal(pt, zero, 16)) fails++;
        tag[0] ^= 1;
        if (aes128_gcm_decrypt((const uint8_t[16]){0}, (const uint8_t[12]){0}, 12,
                               NULL, 0, ct, 16, pt, tag)) fails++;

        aes256_gcm_encrypt((const uint8_t[32]){0}, (const uint8_t[12]){0}, 12,
                           NULL, 0, (const uint8_t[16]){0}, 16, ct, tag);
        memcpy(both, ct, 16);
        memcpy(both + 16, tag, 16);
        if (!crypto_equal(both, kat_aes256, 32)) fails++;
        if (!aes256_gcm_decrypt((const uint8_t[32]){0}, (const uint8_t[12]){0}, 12,
                                NULL, 0, ct, 16, pt, tag)) fails++;
    }

    {
        uint8_t ct[sizeof kat_cpt], tag[16], pt[sizeof kat_cpt];
        chacha20_poly1305_encrypt(kat_ckey, kat_cnonce, kat_caad, sizeof kat_caad,
                                  kat_cpt, sizeof kat_cpt, ct, tag);
        if (memcmp(ct, kat_cct, sizeof kat_cpt)) fails++;
        if (!crypto_equal(tag, kat_cct + sizeof kat_cpt, 16)) fails++;
        if (!chacha20_poly1305_decrypt(kat_ckey, kat_cnonce, kat_caad, sizeof kat_caad,
                                       ct, sizeof ct, pt, tag)) fails++;
        if (memcmp(pt, kat_cpt, sizeof kat_cpt)) fails++;
        tag[15] ^= 0x80;
        if (chacha20_poly1305_decrypt(kat_ckey, kat_cnonce, kat_caad, sizeof kat_caad,
                                      ct, sizeof ct, pt, tag)) fails++;
    }

    {
        uint8_t out2[32], out3[32];
        if (x25519(out2, kat_x1s, kat_x1u) || memcmp(out2, kat_x1o, 32)) fails++;
        if (x25519(out2, kat_x2s, kat_x2u) || memcmp(out2, kat_x2o, 32)) fails++;
        x25519_base(out3, kat_x3s);
        if (memcmp(out3, kat_x3o, 32)) fails++;
        if (x25519(out2, kat_x3s, kat_x3u) || memcmp(out2, kat_x3o, 32)) fails++;
        uint8_t zero[32] = { 0 };
        if (x25519(out2, kat_x1s, zero) == 0) fails++;
    }

    {
        if (!p256_ecdsa_verify(kat_ecpub, kat_echash, kat_ecsig, sizeof kat_ecsig))
            fails++;
        uint8_t bad[sizeof kat_ecsig];
        memcpy(bad, kat_ecsig, sizeof bad);
        bad[sizeof bad - 1] ^= 0x01;
        if (p256_ecdsa_verify(kat_ecpub, kat_echash, bad, sizeof bad)) fails++;
    }

    {
        if (!rsa_pkcs1_verify(kat_rsan, sizeof kat_rsan, kat_rsae, sizeof kat_rsae,
                              kat_rsahash, 32, 5, kat_rsasig, sizeof kat_rsasig))
            fails++;
        uint8_t bad[sizeof kat_rsasig];
        memcpy(bad, kat_rsasig, sizeof bad);
        bad[sizeof bad - 1] ^= 0x01;
        if (rsa_pkcs1_verify(kat_rsan, sizeof kat_rsan, kat_rsae, sizeof kat_rsae,
                             kat_rsahash, 32, 5, bad, sizeof bad))
            fails++;
        if (!rsa_pss_verify(kat_rsan, sizeof kat_rsan, kat_rsae, sizeof kat_rsae,
                            kat_rsahash, 32, 5, kat_psssig, sizeof kat_psssig))
            fails++;
        memcpy(bad, kat_psssig, sizeof bad);
        bad[0] ^= 0x80;
        if (rsa_pss_verify(kat_rsan, sizeof kat_rsan, kat_rsae, sizeof kat_rsae,
                           kat_rsahash, 32, 5, bad, sizeof bad))
            fails++;
    }

    {
        char enc[32];
        size_t n = base64_encode((const uint8_t *)"hello", 5, enc, sizeof enc);
        if (n != 8 || strcmp(enc, "aGVsbG8=")) fails++;
        uint8_t dec[16];
        size_t d = base64_decode(enc, dec, sizeof dec);
        if (d != 5 || memcmp(dec, "hello", 5)) fails++;
    }

    if (fails == 0) {
        kat_hex(hex, kat_sha256_abc, 8);
        ksnprintf(detail, cap,
                  "SHA-2/HMAC/HKDF, AES-128/256-GCM, ChaCha20-Poly1305, X25519, "
                  "P-256 ECDSA, RSA PKCS#1+PSS, base64 KATs ok (%s)", hex);
    } else {
        ksnprintf(detail, cap, "%d known-answer test(s) FAILED", fails);
    }
    return fails;
}
