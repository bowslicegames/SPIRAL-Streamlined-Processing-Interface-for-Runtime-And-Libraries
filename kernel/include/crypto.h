/* Spiral - cryptographic primitives used by TLS and secure storage
 *
 * Everything here is plain freestanding C11: no libc, no floating point, no
 * dynamic allocation.  The implementations are verified at boot against the
 * published known-answer vectors in crypto_selftest(), so a broken build is
 * caught before the browser can trust a certificate.
 *
 * The primitives are the minimum a TLS 1.3 / TLS 1.2 client needs:
 * SHA-256/384, HMAC, HKDF, AES-GCM, ChaCha20-Poly1305, X25519, P-256 ECDSA
 * verification and RSA PKCS#1 v1.5 / PSS verification (for certificate
 * chains only -- Spiral never performs a private-key operation).
 */
#ifndef SPIRAL_CRYPTO_H
#define SPIRAL_CRYPTO_H

#include "kernel.h"

/* ------------------------------------------------------------- SHA-256 */
typedef struct {
    uint32_t h[8];
    uint64_t total;
    uint8_t  buf[64];
    size_t   buflen;
} sha256_ctx;

void sha256_init(sha256_ctx *c);
void sha256_update(sha256_ctx *c, const void *data, size_t len);
void sha256_final(sha256_ctx *c, uint8_t out[32]);
void sha256(const void *data, size_t len, uint8_t out[32]);

typedef struct {
    uint64_t h[8];
    uint64_t total;
    uint8_t  buf[128];
    size_t   buflen;
} sha512_ctx;

void sha384_init(sha512_ctx *c);
void sha384_update(sha512_ctx *c, const void *data, size_t len);
void sha384_final(sha512_ctx *c, uint8_t out[48]);
void sha384(const void *data, size_t len, uint8_t out[48]);
void sha512_init(sha512_ctx *c);
void sha512_update(sha512_ctx *c, const void *data, size_t len);
void sha512_final(sha512_ctx *c, uint8_t out[64]);

/* ---------------------------------------------------------------- HMAC */
void hmac_sha256(const void *key, size_t keylen, const void *msg, size_t msglen,
                 uint8_t out[32]);
void hmac_sha384(const void *key, size_t keylen, const void *msg, size_t msglen,
                 uint8_t out[48]);

/* RFC 5869 extract-then-expand. */
void hkdf_extract_sha256(const uint8_t *salt, size_t saltlen,
                         const uint8_t *ikm, size_t ikmlen, uint8_t prk[32]);
void hkdf_expand_sha256(const uint8_t prk[32], const uint8_t *info, size_t infolen,
                        uint8_t *out, size_t outlen);
void hkdf_sha256(const uint8_t *salt, size_t saltlen, const uint8_t *ikm, size_t ikmlen,
                 const uint8_t *info, size_t infolen, uint8_t *out, size_t outlen);

/* ------------------------------------------------------------- AES-GCM */
/* 128- and 256-bit keys.  `iv` is 12 bytes for TLS; other lengths use the
 * GHASH construction (SP 800-38D).  `in` and `out` may alias. */
void aes128_gcm_encrypt(const uint8_t key[16], const uint8_t *iv, size_t ivlen,
                        const uint8_t *aad, size_t aadlen, const uint8_t *in,
                        size_t len, uint8_t *out, uint8_t tag[16]);
bool aes128_gcm_decrypt(const uint8_t key[16], const uint8_t *iv, size_t ivlen,
                        const uint8_t *aad, size_t aadlen, const uint8_t *in,
                        size_t len, uint8_t *out, const uint8_t tag[16]);
void aes256_gcm_encrypt(const uint8_t key[32], const uint8_t *iv, size_t ivlen,
                        const uint8_t *aad, size_t aadlen, const uint8_t *in,
                        size_t len, uint8_t *out, uint8_t tag[16]);
bool aes256_gcm_decrypt(const uint8_t key[32], const uint8_t *iv, size_t ivlen,
                        const uint8_t *aad, size_t aadlen, const uint8_t *in,
                        size_t len, uint8_t *out, const uint8_t tag[16]);

void chacha20_poly1305_encrypt(const uint8_t key[32], const uint8_t nonce[12],
                               const uint8_t *aad, size_t aadlen, const uint8_t *in,
                               size_t len, uint8_t *out, uint8_t tag[16]);
bool chacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[12],
                               const uint8_t *aad, size_t aadlen, const uint8_t *in,
                               size_t len, uint8_t *out, const uint8_t tag[16]);

/* ------------------------------------------------------------ key agreement */
/* RFC 7748.  Returns 0 on success, negative when the peer point is invalid
 * (low order or not on the curve). */
int x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
void x25519_base(uint8_t out[32], const uint8_t scalar[32]);

/* ------------------------------------------------------ signature verify */
/* `pub` is an uncompressed P-256 point (x||y, 32 bytes each).  `sig` is a
 * DER-encoded ECDSA-Sig-Value. */
bool p256_ecdsa_verify(const uint8_t pub[64], const uint8_t hash[32],
                       const uint8_t *sig, size_t siglen);

/* RSASSA-PKCS1-v1_5 over the given hash.  hash_id: 1 = MD5, 2 = SHA-1,
 * 5 = SHA-256, 6 = SHA-384, 7 = SHA-512 (the DER DigestInfo prefix). */
bool rsa_pkcs1_verify(const uint8_t *n, size_t nlen, const uint8_t *e, size_t elen,
                      const uint8_t *hash, size_t hashlen, int hash_id,
                      const uint8_t *sig, size_t siglen);

/* RSASSA-PSS with MGF1 over the same hash. */
bool rsa_pss_verify(const uint8_t *n, size_t nlen, const uint8_t *e, size_t elen,
                    const uint8_t *hash, size_t hashlen, int hash_id,
                    const uint8_t *sig, size_t siglen);

/* --------------------------------------------------------------- encodings */
size_t base64_decode(const char *in, uint8_t *out, size_t cap);
size_t base64_encode(const uint8_t *in, size_t len, char *out, size_t cap);
void   crypto_random_bytes(void *dst, size_t n);   /* arch_random_bytes wrapper */
bool   crypto_equal(const void *a, const void *b, size_t n);  /* constant time */

/* Known-answer tests for every primitive above.  Returns 0 when all pass. */
int crypto_selftest(char *detail, size_t cap);

#endif /* SPIRAL_CRYPTO_H */
