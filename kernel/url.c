/* Spiral - URL parsing and resolution */
#include "url.h"

bool url_parse(const char *s, url_t *out) {
    if (!s || !out) return false;
    memset(out, 0, sizeof *out);
    while (*s == ' ') s++;
    bool https;
    const char *p;
    if (!strncmp(s, "https://", 8)) { https = true; p = s + 8; }
    else if (!strncmp(s, "http://", 7)) { https = false; p = s + 7; }
    else return false;
    out->https = https;
    strcpy(out->scheme, https ? "https" : "http");
    out->port = https ? 443 : 80;

    const char *auth = p;
    while (*p && *p != '/' && *p != '?' && *p != '#') p++;
    size_t alen = (size_t)(p - auth);
    if (!alen) return false;
    const char *host = auth;
    size_t hlen = alen;
    const char *port = NULL;
    if (auth[0] == '[') {
        const char *close = NULL;
        for (size_t i = 0; i < alen; i++) if (auth[i] == ']') { close = auth + i; break; }
        if (!close) return false;
        hlen = (size_t)(close - auth) + 1;
        if (close + 1 < auth + alen && close[1] == ':') port = close + 2;
    } else {
        for (size_t i = 0; i < alen; i++) if (auth[i] == ':') { port = auth + i + 1; hlen = i; break; }
    }
    if (!hlen || hlen >= URL_HOST_MAX) return false;
    memcpy(out->host, host, hlen);
    out->host[hlen] = 0;
    if (port) {
        long v = strtol(port, NULL, 10);
        if (v <= 0 || v > 65535) return false;
        out->port = (uint16_t)v;
        out->has_port = true;
    }
    if (*p == '/') {
        const char *start = p;
        while (*p && *p != '?' && *p != '#') p++;
        size_t n = (size_t)(p - start);
        if (n >= sizeof out->path) return false;
        memcpy(out->path, start, n);
        out->path[n] = 0;
    } else {
        strcpy(out->path, "/");
    }
    if (*p == '?') {
        p++;
        const char *start = p;
        while (*p && *p != '#') p++;
        size_t n = (size_t)(p - start);
        if (n >= sizeof out->query) return false;
        memcpy(out->query, start, n);
        out->query[n] = 0;
    }
    if (*p == '#') {
        p++;
        size_t n = strlen(p);
        if (n >= sizeof out->fragment) n = sizeof out->fragment - 1;
        memcpy(out->fragment, p, n);
        out->fragment[n] = 0;
    }
    return true;
}

static void strip_query_fragment(const char *in, char *out, size_t cap) {
    size_t i = 0;
    while (in[i] && in[i] != '?' && in[i] != '#' && i + 1 < cap) { out[i] = in[i]; i++; }
    out[i] = 0;
}

bool url_resolve(const char *base, const char *href, char *out, size_t cap) {
    if (!href || !*href) return false;
    if (!strncmp(href, "http://", 7) || !strncmp(href, "https://", 8)) {
        size_t n = strlen(href);
        if (n >= cap) return false;
        strcpy(out, href);
        return true;
    }
    if (!strncmp(href, "//", 2)) {
        const char *scheme = strstr(base, "://");
        if (!scheme) return false;
        size_t sl = (size_t)(scheme - base);
        if (sl + strlen(href) + 2 >= cap) return false;
        memcpy(out, base, sl);
        out[sl] = ':';
        strcpy(out + sl + 1, href);
        return true;
    }
    if (href[0] == '#') {
        size_t n = strlen(base);
        if (n >= cap) return false;
        strcpy(out, base);
        return true;
    }
    const char *scheme = strstr(base, "://");
    if (!scheme) return false;
    const char *authority = scheme + 3;
    const char *slash = strchr(authority, '/');
    size_t auth_end = slash ? (size_t)(slash - base) : strlen(base);
    if (href[0] == '/') {
        if (auth_end + strlen(href) >= cap) return false;
        memcpy(out, base, auth_end);
        strcpy(out + auth_end, href);
        return true;
    }
    if (href[0] == '?') {
        char tmp[URL_MAX];
        strip_query_fragment(base, tmp, sizeof tmp);
        if (strlen(tmp) + strlen(href) >= cap) return false;
        strcpy(out, tmp);
        strcat(out, href);
        return true;
    }
    /* Relative path: replace everything after the last '/' of the base path. */
    char tmp[URL_MAX];
    strip_query_fragment(base, tmp, sizeof tmp);
    size_t n = strlen(tmp);
    size_t dir = n;
    while (dir > auth_end && tmp[dir - 1] != '/') dir--;
    if (dir < auth_end) dir = auth_end;
    if (dir + strlen(href) >= cap) return false;
    memcpy(out, tmp, dir);
    out[dir] = 0;
    strcat(out, href);
    return true;
}

void url_target(const url_t *u, char *out, size_t cap) {
    if (u->query[0]) ksnprintf(out, cap, "%s?%s", u->path[0] ? u->path : "/", u->query);
    else ksnprintf(out, cap, "%s", u->path[0] ? u->path : "/");
}

void url_host_header(const url_t *u, char *out, size_t cap) {
    if (u->has_port) ksnprintf(out, cap, "%s:%u", u->host, (unsigned)u->port);
    else ksnprintf(out, cap, "%s", u->host);
}

bool url_same_origin(const url_t *a, const url_t *b) {
    return a->https == b->https && !strcmp(a->host, b->host) &&
           a->port == b->port;
}

void url_encode(const char *in, char *out, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < cap; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out[o++] = (char)c;
        } else if (c == ' ') {
            out[o++] = '+';
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = 0;
}

bool url_looks_like_query(const char *s) {
    if (!s || !*s) return true;
    if (strstr(s, "://")) return false;
    if (strchr(s, ' ')) return true;
    for (const char *p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '.' || *p == '-' || *p == ':' ||
              *p == '/' || *p == '?' || *p == '#' || *p == '&' || *p == '=' ||
              *p == '%' || *p == '_' || *p == '~' || *p == '[' || *p == ']'))
            return true;
    const char *dot = strchr(s, '.');
    return dot == NULL;
}

int url_selftest(char *detail, size_t cap) {
    int fails = 0;
    url_t u;
    if (!url_parse("https://example.com/a/b?x=1&y=2#frag", &u) || !u.https ||
        strcmp(u.host, "example.com") || u.port != 443 || strcmp(u.path, "/a/b") ||
        strcmp(u.query, "x=1&y=2") || strcmp(u.fragment, "frag")) fails++;
    if (!url_parse("http://127.0.0.1:8080/", &u) || u.https || u.port != 8080 ||
        !u.has_port || strcmp(u.host, "127.0.0.1") || strcmp(u.path, "/")) fails++;
    if (!url_parse("http://[::1]:8000/x", &u) || strcmp(u.host, "[::1]") ||
        u.port != 8000 || strcmp(u.path, "/x")) fails++;
    char out[URL_MAX];
    if (!url_resolve("http://example.com/dir/page.html?q=1", "img.png", out, sizeof out) ||
        strcmp(out, "http://example.com/dir/img.png")) fails++;
    if (!url_resolve("https://example.com/dir/page.html", "/root", out, sizeof out) ||
        strcmp(out, "https://example.com/root")) fails++;
    if (!url_resolve("https://example.com/dir/page.html", "//cdn.test/a.js", out, sizeof out) ||
        strcmp(out, "https://cdn.test/a.js")) fails++;
    if (!url_resolve("https://example.com/a/b?x=1", "?y=2", out, sizeof out) ||
        strcmp(out, "https://example.com/a/b?y=2")) fails++;
    if (url_looks_like_query("hello world") != true ||
        url_looks_like_query("example.com") != false ||
        url_looks_like_query("https://example.com") != false) fails++;
    if (cap && !fails) strcpy(detail, "parse, resolve, relative, query detection ok");
    return fails;
}
