/* Spiral - URL parsing and resolution (RFC 3986 subset) */
#ifndef SPIRAL_URL_H
#define SPIRAL_URL_H

#include "kernel.h"

#define URL_MAX 512
#define URL_HOST_MAX 96

typedef struct {
    char     scheme[8];        /* "http" or "https" */
    char     host[URL_HOST_MAX];
    uint16_t port;
    char     path[320];        /* always starts with '/' */
    char     query[192];       /* without '?' */
    char     fragment[64];     /* without '#' */
    bool     https;
    bool     has_port;
} url_t;

bool url_parse(const char *s, url_t *out);
/* Resolve `href` against `base` (a full URL) into `out`. */
bool url_resolve(const char *base, const char *href, char *out, size_t cap);
/* Percent-encode a query value into out. */
void url_encode(const char *in, char *out, size_t cap);
/* Rebuild the request target: path + "?" + query. */
void url_target(const url_t *u, char *out, size_t cap);
/* Host header value: host plus :port when not the scheme default. */
void url_host_header(const url_t *u, char *out, size_t cap);
bool url_same_origin(const url_t *a, const url_t *b);
/* True when the input looks like a search phrase rather than an address. */
bool url_looks_like_query(const char *s);

int url_selftest(char *detail, size_t cap);

#endif /* SPIRAL_URL_H */
