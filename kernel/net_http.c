/* Spiral - HTTP client and server
 *
 * The client is deliberately HTTP/1.0 with `Connection: close`: one request,
 * read until the peer closes.  The server answers GET and HEAD from a
 * directory tree with Content-Length, so an inbound connection from another
 * machine gets a normal response.
 */
#include "net_internal.h"

#define HTTP_BODY_MAX 16384
#define HTTP_CT_MAX   48

typedef struct {
    int    status;
    size_t body_off;
    size_t body_len;
    char   ct[HTTP_CT_MAX];
    bool   chunked;
    long   content_length;
} http_parsed_t;

static char http_req[320];

static int ci_ncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return (unsigned char)x - (unsigned char)y;
        if (!x) return 0;
    }
    return 0;
}

static const char *ci_find(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++)
        if (!ci_ncmp(p, needle, n)) return p;
    return NULL;
}

bool http_url_parse(const char *url, char *host, size_t host_cap, uint16_t *port,
                    char *path, size_t path_cap) {
    if (!url || ci_ncmp(url, "http://", 7)) return false;
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    size_t hlen = slash ? (size_t)(slash - p) : strlen(p);
    if (!hlen || hlen >= host_cap) return false;
    const char *colon = NULL;
    for (size_t i = 0; i < hlen; i++) if (p[i] == ':') colon = p + i;
    size_t host_len = colon ? (size_t)(colon - p) : hlen;
    if (!host_len || host_len >= host_cap) return false;
    memcpy(host, p, host_len);
    host[host_len] = 0;
    *port = 80;
    if (colon) {
        long v = strtol(colon + 1, NULL, 10);
        if (v <= 0 || v > 65535) return false;
        *port = (uint16_t)v;
    }
    const char *pp = slash ? slash : "/";
    if (strlen(pp) >= path_cap) return false;
    strcpy(path, pp);
    return true;
}

static bool header_end(const char *buf, size_t len, size_t *body) {
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' &&
            buf[i + 3] == '\n') {
            *body = i + 4;
            return true;
        }
    }
    for (size_t i = 0; i + 1 < len; i++) {
        if (buf[i] == '\n' && buf[i + 1] == '\n') {
            *body = i + 2;
            return true;
        }
    }
    return false;
}

/* Copy the value of a header from the header block (before body_off). */
static bool header_value(const char *buf, size_t hdr_end, const char *name,
                         char *out, size_t cap) {
    size_t nlen = strlen(name);
    size_t i = 0;
    while (i < hdr_end) {
        size_t line = i;
        while (line < hdr_end && buf[line] != '\n' && buf[line] != '\r') line++;
        size_t len = line - i;
        if (len > nlen && !ci_ncmp(buf + i, name, nlen) && buf[i + nlen] == ':') {
            size_t v = i + nlen + 1;
            while (v < line && (buf[v] == ' ' || buf[v] == '\t')) v++;
            size_t end = v;
            while (end < line && buf[end] != '\r' && buf[end] != '\n') end++;
            size_t n = end - v;
            if (n >= cap) n = cap - 1;
            memcpy(out, buf + v, n);
            out[n] = 0;
            return true;
        }
        while (i < hdr_end && buf[i] != '\n') i++;
        if (i < hdr_end) i++;
    }
    return false;
}

static bool http_parse_response(const char *buf, size_t len, http_parsed_t *p) {
    memset(p, 0, sizeof *p);
    p->content_length = -1;
    if (len < 12 || ci_ncmp(buf, "HTTP/", 5)) return false;
    const char *sp = NULL;
    for (size_t i = 0; i < len && buf[i] != '\n'; i++)
        if (buf[i] == ' ') { sp = buf + i; break; }
    if (!sp) return false;
    p->status = (int)strtol(sp + 1, NULL, 10);
    if (p->status < 100 || p->status > 599) return false;
    size_t body;
    if (!header_end(buf, len, &body)) return false;
    p->body_off = body;
    p->body_len = len - body;

    char tmp[64];
    if (header_value(buf, body, "Content-Type", tmp, sizeof tmp)) {
        strncpy(p->ct, tmp, sizeof p->ct - 1);
    }
    if (header_value(buf, body, "Content-Length", tmp, sizeof tmp)) {
        long v = strtol(tmp, NULL, 10);
        if (v >= 0) p->content_length = v;
    }
    if (header_value(buf, body, "Transfer-Encoding", tmp, sizeof tmp) &&
        ci_find(tmp, "chunked")) {
        p->chunked = true;
    }
    if (!p->chunked && p->content_length >= 0 &&
        p->body_len > (size_t)p->content_length) {
        p->body_len = (size_t)p->content_length;
    }
    return true;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t http_dechunk(char *b, size_t len) {
    size_t in = 0, out = 0;
    while (in < len) {
        size_t size = 0;
        int digits = 0;
        while (in < len && digits < 8) {
            int v = hex_val(b[in]);
            if (v < 0) break;
            size = size * 16 + (size_t)v;
            in++;
            digits++;
        }
        if (!digits) break;
        while (in < len && b[in] != '\n') in++;
        if (in < len) in++;
        if (!size) break;
        if (in + size > len) size = len - in;
        memmove(b + out, b + in, size);
        out += size;
        in += size;
        while (in < len && (b[in] == '\r' || b[in] == '\n')) in++;
    }
    return out;
}

int http_fetch(const char *url, char *body, size_t cap, size_t *body_len,
               int *status, char *content_type, size_t ct_cap) {
    if (body_len) *body_len = 0;
    if (status) *status = 0;
    if (content_type && ct_cap) content_type[0] = 0;
    if (!net_ready() || !url || !body || !cap) return -1;

    char host[NET_HOST_MAX], path[192];
    uint16_t port;
    if (!http_url_parse(url, host, sizeof host, &port, path, sizeof path)) return -1;

    uint8_t ip[4];
    if (net_resolve(host, ip, 4000) < 0) return -1;

    int fd = net_socket(NET_TCP);
    if (fd < 0) return -1;
    if (net_connect(fd, ip, port, 6000) < 0) { net_close(fd); return -1; }

    ksnprintf(http_req, sizeof http_req,
              "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: Spiral/0.1\r\n"
              "Accept: */*\r\nConnection: close\r\n\r\n", path, host);
    if (net_send(fd, http_req, strlen(http_req)) < 0) {
        net_close(fd);
        return -1;
    }

    size_t total = 0;
    bool full = false;
    while (total < cap) {
        long n = net_recv(fd, body + total, cap - total, 6000);
        if (n < 0) break;
        if (n == 0) { full = true; break; }
        total += (size_t)n;
    }
    net_close(fd);
    if (!total) return -1;

    http_parsed_t p;
    if (!http_parse_response(body, total, &p)) return -1;
    size_t out_len;
    if (p.chunked) {
        out_len = http_dechunk(body + p.body_off, total - p.body_off);
    } else {
        out_len = p.body_len;
    }
    if (out_len > cap - p.body_off) out_len = cap - p.body_off;
    memmove(body, body + p.body_off, out_len);
    if (body_len) *body_len = out_len;
    if (status) *status = p.status;
    if (content_type && ct_cap) {
        strncpy(content_type, p.ct, ct_cap - 1);
        content_type[ct_cap - 1] = 0;
    }
    (void)full;
    return 0;
}

/* ------------------------------------------------------------------- server */

static struct {
    bool     running;
    uint16_t port;
    int      fd;
    char     root[120];
    uint64_t hits;
} srv;

static bool serving;

static void mime_type(const char *path, char *out, size_t cap) {
    const char *ext = strrchr(path, '.');
    if (!ext) { strncpy(out, "application/octet-stream", cap - 1); out[cap - 1] = 0; return; }
    if (!ci_ncmp(ext, ".html", 5) || !ci_ncmp(ext, ".htm", 4))
        strncpy(out, "text/html; charset=utf-8", cap - 1);
    else if (!ci_ncmp(ext, ".txt", 4) || !ci_ncmp(ext, ".md", 3))
        strncpy(out, "text/plain; charset=utf-8", cap - 1);
    else if (!ci_ncmp(ext, ".css", 4))
        strncpy(out, "text/css", cap - 1);
    else if (!ci_ncmp(ext, ".js", 3))
        strncpy(out, "text/javascript", cap - 1);
    else if (!ci_ncmp(ext, ".png", 4))
        strncpy(out, "image/png", cap - 1);
    else if (!ci_ncmp(ext, ".jpg", 4) || !ci_ncmp(ext, ".jpeg", 5))
        strncpy(out, "image/jpeg", cap - 1);
    else if (!ci_ncmp(ext, ".gif", 4))
        strncpy(out, "image/gif", cap - 1);
    else if (!ci_ncmp(ext, ".svg", 4))
        strncpy(out, "image/svg+xml", cap - 1);
    else
        strncpy(out, "application/octet-stream", cap - 1);
    out[cap - 1] = 0;
}

static void http_reply(int fd, int code, const char *reason, const char *type,
                      const char *body, size_t len, bool head) {
    static char hdr[320];
    int n = ksnprintf(hdr, sizeof hdr,
                      "HTTP/1.0 %d %s\r\nContent-Type: %s\r\nContent-Length: %lu\r\n"
                      "Connection: close\r\nServer: Spiral\r\n\r\n",
                      code, reason, type, (unsigned long)len);
    if (n > 0) net_send(fd, hdr, (size_t)n);
    if (!head && body && len) net_send(fd, body, len);
}

/* Turn a request path into a filesystem path below the server root.  The
 * path is percent-decoded first and then checked segment by segment, so an
 * encoded ".." (or an encoded slash) cannot climb out of the root. */
static bool http_path(const char *req, char *out, size_t cap) {
    if (req[0] != '/') return false;
    char decoded[192];
    size_t d = 0;
    for (size_t i = 0; req[i] && req[i] != '?' && req[i] != '#'; i++) {
        char c = req[i];
        if (c == '%') {
            if (!req[i + 1] || !req[i + 2]) return false;
            int hi = hex_val(req[i + 1]), lo = hex_val(req[i + 2]);
            if (hi < 0 || lo < 0) return false;
            c = (char)((hi << 4) | lo);
            i += 2;
        }
        if (c == 0 || d + 1 >= sizeof decoded) return false;
        decoded[d++] = c;
    }
    decoded[d] = 0;

    char clean[192];
    size_t o = 0;
    clean[o++] = '/';
    size_t i = 0;
    while (i < d) {
        while (i < d && decoded[i] == '/') i++;
        size_t start = i;
        while (i < d && decoded[i] != '/') i++;
        size_t len = i - start;
        if (!len) continue;
        if (len == 1 && decoded[start] == '.') continue;
        if (len == 2 && decoded[start] == '.' && decoded[start + 1] == '.')
            return false;
        if (o + len + 2 >= sizeof clean) return false;
        if (o > 1) clean[o++] = '/';
        for (size_t k = 0; k < len; k++) {
            unsigned char c = (unsigned char)decoded[start + k];
            if (c < 0x20 || c == '\\') return false;
            clean[o++] = (char)c;
        }
    }
    clean[o] = 0;
    if (o && clean[o - 1] == '/' && o + 10 < sizeof clean)
        strcpy(clean + o, "index.html");
    int n = ksnprintf(out, cap, "%s%s", srv.root, clean);
    return n > 0 && (size_t)n < cap;
}

static void http_serve(int fd) {
    static char req[1024];
    size_t used = 0;
    while (used < sizeof req - 1) {
        long n = net_recv(fd, req + used, sizeof req - 1 - used, 700);
        if (n <= 0) break;
        used += (size_t)n;
        req[used] = 0;
        if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n")) break;
    }
    req[used] = 0;
    if (!used) { net_close(fd); return; }

    bool head = !strncmp(req, "HEAD ", 5);
    if (!head && strncmp(req, "GET ", 4)) {
        http_reply(fd, 405, "Method Not Allowed", "text/plain", "method not allowed\n",
                   19, false);
        net_close(fd);
        return;
    }
    char *sp = strchr(req, ' ');
    if (!sp) {
        http_reply(fd, 400, "Bad Request", "text/plain", "bad request\n", 12, false);
        net_close(fd);
        return;
    }
    sp++;
    char path[192];
    size_t n = 0;
    while (sp[n] && sp[n] != ' ' && sp[n] != '\r' && sp[n] != '\n' &&
           n < sizeof path - 1) {
        path[n] = sp[n];
        n++;
    }
    path[n] = 0;

    char fspath[320];
    if (!http_path(path, fspath, sizeof fspath)) {
        http_reply(fd, 403, "Forbidden", "text/plain", "forbidden\n", 10, head);
        net_close(fd);
        return;
    }
    fs_node *file = fs_lookup(fspath);
    if (file && file->type == FS_DIR) {
        strncat(fspath, "/index.html", sizeof fspath - strlen(fspath) - 1);
        file = fs_lookup(fspath);
    }
    if (!file || file->type != FS_FILE) {
        http_reply(fd, 404, "Not Found", "text/plain", "not found\n", 10, head);
        net_close(fd);
        return;
    }
    char type[48];
    mime_type(fspath, type, sizeof type);
    http_reply(fd, 200, "OK", type, NULL, file->size, head);
    if (!head) {
        static char chunk[1024];
        size_t off = 0;
        while (off < file->size) {
            size_t want = file->size - off;
            if (want > sizeof chunk) want = sizeof chunk;
            ssize_t got = fs_read(file, off, chunk, want);
            if (got <= 0) break;
            if (net_send(fd, chunk, (size_t)got) < 0) break;
            off += (size_t)got;
        }
    }
    net_close(fd);
}

int http_server_start(uint16_t port, const char *root) {
    if (!net_ready()) return -1;
    if (srv.running) http_server_stop();
    int fd = net_socket(NET_TCP);
    if (fd < 0) return -1;
    if (net_bind(fd, port) < 0 || net_listen(fd) < 0) {
        net_close(fd);
        return -1;
    }
    srv.fd = fd;
    srv.port = (uint16_t)net_local_port(fd);
    srv.running = true;
    srv.hits = 0;
    if (root && *root) {
        strncpy(srv.root, root, sizeof srv.root - 1);
        srv.root[sizeof srv.root - 1] = 0;
    }
    if (!srv.root[0]) strcpy(srv.root, "/home/user/www");
    /* Make the default site real: a directory and an index page, so starting
     * the server from the UI is enough to answer an inbound request. */
    fs_mkdir_p(srv.root);
    char index[200];
    ksnprintf(index, sizeof index, "%s/index.html", srv.root);
    if (!fs_lookup(index)) {
        fs_node *f = NULL;
        if (fs_create(index, &f) == 0 && f) {
            static const char page[] =
                "<!doctype html><title>Spiral OS</title>\n"
                "<h1>Spiral OS is serving this page</h1>\n"
                "<p>This file is <code>/home/user/www/index.html</code> on the\n"
                "machine's own disk.  Edit it in the Editor and reload.</p>\n";
            fs_write(f, 0, page, sizeof page - 1);
        }
    }
    return 0;
}

void http_server_stop(void) {
    if (srv.running && srv.fd >= 0) net_close(srv.fd);
    srv.running = false;
    srv.fd = -1;
}

bool http_server_running(uint16_t *port) {
    if (port) *port = srv.port;
    return srv.running;
}

void http_server_set_root(const char *root) {
    if (!root) return;
    strncpy(srv.root, root, sizeof srv.root - 1);
    srv.root[sizeof srv.root - 1] = 0;
}

const char *http_server_root(void) { return srv.root[0] ? srv.root : "/home/user/www"; }

uint64_t http_server_hits(void) { return srv.hits; }

void net_http_poll(void) {
    if (!srv.running || serving) return;
    serving = true;
    for (int i = 0; i < 2; i++) {
        uint8_t peer[4];
        uint16_t port;
        int fd = net_accept(srv.fd, peer, &port, 0);
        if (fd < 0) break;
        srv.hits++;
        http_serve(fd);
    }
    serving = false;
}

/* ------------------------------------------------------------------- selftest */

int net_http_selftest(stream_t *out) {
    int fails = 0;
    char host[NET_HOST_MAX], path[192];
    uint16_t port = 0;
    if (!http_url_parse("http://example.com:8080/a/b?x=1", host, sizeof host, &port,
                        path, sizeof path) ||
        strcmp(host, "example.com") || port != 8080 || strcmp(path, "/a/b?x=1")) {
        stream_printf(out, "  network: url parser\n");
        fails++;
    }
    if (!http_url_parse("http://10.0.2.2", host, sizeof host, &port, path, sizeof path) ||
        port != 80 || strcmp(host, "10.0.2.2") || strcmp(path, "/")) {
        stream_printf(out, "  network: url parser defaults\n");
        fails++;
    }
    if (http_url_parse("https://example.com/", host, sizeof host, &port, path, sizeof path) ||
        http_url_parse("example.com/", host, sizeof host, &port, path, sizeof path)) {
        stream_printf(out, "  network: url parser accepted an unsupported url\n");
        fails++;
    }

    static const char resp[] = "HTTP/1.0 200 OK\r\nContent-Length: 5\r\n"
                         "Content-Type: text/plain\r\n\r\nhello";
    http_parsed_t p;
    if (!http_parse_response(resp, strlen(resp), &p) || p.status != 200 ||
        p.body_len != 5 || strcmp(resp + p.body_off, "hello") ||
        strcmp(p.ct, "text/plain")) {
        stream_printf(out, "  network: http response parser\n");
        fails++;
    }
    static const char chunked[] = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                            "4\r\nWiki\r\n5\r\npedia\r\n0\r\n\r\n";
    if (!http_parse_response(chunked, strlen(chunked), &p) || !p.chunked) {
        stream_printf(out, "  network: chunked response marker\n");
        fails++;
    } else {
        /* http_dechunk() rewrites its buffer in place.  Decoding the fixture
         * itself made a second run of this suite parse the mutated bytes,
         * and a stale body offset then ran past the fixture into the
         * neighbouring one.  Decode a copy: the fixtures stay immutable and
         * the check is repeatable. */
        char work[128];
        size_t blen = strlen(chunked) - p.body_off;
        if (blen > sizeof work - 1) blen = sizeof work - 1;
        memcpy(work, chunked + p.body_off, blen);
        work[blen] = 0;
        size_t n = http_dechunk(work, blen);
        if (n != 9 || strncmp(work, "Wikipedia", 9)) {
            stream_printf(out, "  network: chunked decoder\n");
            fails++;
        }
    }
    static const char bad[] = "not http at all";
    if (http_parse_response(bad, strlen(bad), &p)) {
        stream_printf(out, "  network: http parser accepted garbage\n");
        fails++;
    }
    return fails;
}
