/* Spiral - graphical browser: navigation, transport and tab state */
#include "browser.h"
#include "layout.h"
#include "image.h"
#include "tls.h"
#include "url.h"
#include "net.h"
#include "fs.h"
#include "gfx.h"

#define BODY_MAX   (512 * 1024)
#define FETCH_MAX  (2 * 1024 * 1024)
#define CSS_MAX    (96 * 1024)

typedef struct {
    layout_page *page;
    char url[256];
    char title[128];
    char status[160];
    int  scroll, zoom;
    bool secure;
    char cipher[48];
    char *source;                 /* this tab's document, for downloads */
    size_t source_len;
    char hist[12][256];
    int  nhist, hist_at;
    bool failed, loading;
} btab_t;

typedef struct {
    char name[40];
    char value[96];
    char domain[96];
    char path[32];
    bool secure;
} bcookie_t;

typedef struct {
    char url[256];
    char title[64];
} bmark_t;

typedef struct {
    char name[96];
    int  bytes;
} bdown_t;

struct browser {
    btab_t tabs[BROWSER_TABS];
    int    ntab, active;
    int    viewport_w, viewport_h;
    char   home[256];
    char   search[256];
    dom_node *focus;
    char  *body;
    size_t body_len;
    char   body_url[256];
    char   body_ct[64];
    bcookie_t cookies[32];
    int    ncookies;
    bmark_t marks[32];
    int    nmarks;
    char   history[64][256];
    int    nhistory;
    bdown_t downloads[16];
    int    ndownloads;
    char   find[64];
    int    find_pos, find_total;
    int    find_x, find_y, find_w, find_h;
    bool   find_open;
    void (*pump)(void *);
    void  *pump_ctx;
    browser_view_t view;
};

static void browser_update_view(browser_t *b);

/* ------------------------------------------------------------- storage */

static void ensure_dir(void) {
    fs_mkdir_p("/home/user/.browser");
    fs_mkdir_p("/home/user/Downloads");
}

static char line_scratch[64][256];

static int load_lines(const char *path, char out[][256], int max) {
    fs_node *f = fs_lookup(path);
    if (!f || f->type != FS_FILE) return 0;
    static char buf[8192];
    size_t n = f->size < sizeof buf - 1 ? f->size : sizeof buf - 1;
    if (fs_read(f, 0, buf, n) <= 0) return 0;
    buf[n] = 0;
    int count = 0;
    char *p = buf;
    while (*p && count < max) {
        char *e = p;
        while (*e && *e != '\n') e++;
        size_t len = (size_t)(e - p);
        if (len >= 256) len = 255;
        memcpy(out[count], p, len);
        out[count][len] = 0;
        if (len) count++;
        if (!*e) break;
        p = e + 1;
    }
    return count;
}

static void save_lines(const char *path, char (*lines)[256], int n) {
    ensure_dir();
    fs_node *f = fs_lookup(path);
    if (!f) {
        if (fs_create(path, &f) != 0) return;
    }
    if (!f) return;
    fs_truncate(f);
    size_t off = 0;
    for (int i = 0; i < n; i++) {
        size_t len = strlen(lines[i]);
        if (!len) continue;
        fs_write(f, off, lines[i], len);
        off += len;
        fs_write(f, off, "\n", 1);
        off += 1;
    }
}

static void save_state(browser_t *b) {
    int n = b->nhistory < 64 ? b->nhistory : 64;
    for (int i = 0; i < n; i++) ksnprintf(line_scratch[i], 256, "%s", b->history[i]);
    save_lines("/home/user/.browser/history", line_scratch, n);
    for (int i = 0; i < b->nmarks; i++)
        ksnprintf(line_scratch[i], 256, "%s\t%s", b->marks[i].url, b->marks[i].title);
    save_lines("/home/user/.browser/bookmarks", line_scratch, b->nmarks);
    char settings[2][256];
    ksnprintf(settings[0], 256, "home\t%s", b->home);
    ksnprintf(settings[1], 256, "search\t%s", b->search);
    save_lines("/home/user/.browser/settings", settings, 2);
}

static void load_state(browser_t *b) {
    char (*lines)[256] = line_scratch;
    int n = load_lines("/home/user/.browser/settings", lines, 64);
    for (int i = 0; i < n; i++) {
        if (!strncmp(lines[i], "home\t", 5)) {
            ksnprintf(b->home, sizeof b->home, "%s", lines[i] + 5);
        } else if (!strncmp(lines[i], "search\t", 7)) {
            ksnprintf(b->search, sizeof b->search, "%s", lines[i] + 7);
        }
    }
    n = load_lines("/home/user/.browser/bookmarks", lines, 32);
    for (int i = 0; i < n && b->nmarks < 32; i++) {
        char *tab = strchr(lines[i], '\t');
        if (tab) {
            *tab = 0;
            ksnprintf(b->marks[b->nmarks].title, sizeof b->marks[0].title, "%s", tab + 1);
        } else {
            ksnprintf(b->marks[b->nmarks].title, sizeof b->marks[0].title, "%s", lines[i]);
        }
        ksnprintf(b->marks[b->nmarks].url, sizeof b->marks[0].url, "%s", lines[i]);
        b->nmarks++;
    }
    n = load_lines("/home/user/.browser/history", lines, 64);
    for (int i = 0; i < n; i++)
        ksnprintf(b->history[b->nhistory < 64 ? b->nhistory++ : 63], 256, "%s", lines[i]);
}

/* ---------------------------------------------------------------- cookies */

static bool domain_match(const char *cookie_domain, const char *host);

/* Reject single-label and common multi-label public suffixes.  A full PSL is
 * too large for the kernel; this covers the suffixes that would otherwise let
 * one site plant cookies across a whole TLD or registry. */
static bool cookie_domain_allowed(const char *dom, const char *host) {
    static const char *const suffixes[] = {
        "com", "org", "net", "edu", "gov", "mil", "int", "io", "co", "ai",
        "co.uk", "org.uk", "ac.uk", "gov.uk", "com.au", "net.au", "org.au",
        "co.jp", "ne.jp", "or.jp", "com.br", "com.cn", "com.tw", "co.in",
        "co.nz", "com.mx", "com.tr", "com.sg", "com.hk", "github.io",
        "appspot.com", "herokuapp.com"
    };
    if (!dom[0] || !strchr(dom, '.')) return false;
    for (size_t i = 0; i < sizeof suffixes / sizeof suffixes[0]; i++)
        if (!strcasecmp(dom, suffixes[i])) return false;
    return domain_match(dom, host);
}

static void cookie_store(browser_t *b, const char *set_cookie, const char *host, bool secure) {
    while (*set_cookie == ' ') set_cookie++;
    const char *eq = strchr(set_cookie, '=');
    if (!eq) return;
    size_t nlen = (size_t)(eq - set_cookie);
    if (!nlen || nlen >= 40) return;
    char name[40], value[96];
    memcpy(name, set_cookie, nlen);
    name[nlen] = 0;
    const char *v = eq + 1;
    const char *semi = strchr(v, ';');
    size_t vlen = semi ? (size_t)(semi - v) : strlen(v);
    if (vlen >= sizeof value) vlen = sizeof value - 1;
    memcpy(value, v, vlen);
    value[vlen] = 0;
    if (b->ncookies >= 32) {
        memmove(&b->cookies[0], &b->cookies[1], sizeof b->cookies[0] * 31);
        b->ncookies = 31;
    }
    bcookie_t *c = &b->cookies[b->ncookies++];
    memset(c, 0, sizeof *c);
    ksnprintf(c->name, sizeof c->name, "%s", name);
    ksnprintf(c->value, sizeof c->value, "%s", value);
    ksnprintf(c->domain, sizeof c->domain, "%s", host);
    strcpy(c->path, "/");
    c->secure = secure;
    const char *attr = semi;
    while (attr && *attr) {
        while (*attr == ';' || *attr == ' ') attr++;
        if (!strncasecmp(attr, "domain=", 7)) {
            const char *d = attr + 7;
            size_t n = 0;
            char dom[96];
            while (d[n] && d[n] != ';' && d[n] != ' ' && n + 1 < sizeof dom) n++;
            while (n && d[0] == '.') { d++; n--; }
            memcpy(dom, d, n);
            dom[n] = 0;
            /* A page may only set a cookie for its own host or a parent
             * domain of it.  Anything else is ignored, not silently stored. */
            if (cookie_domain_allowed(dom, host))
                ksnprintf(c->domain, sizeof c->domain, "%s", dom);
        } else if (!strncasecmp(attr, "path=", 5)) {
            const char *d = attr + 5;
            size_t n = 0;
            while (d[n] && d[n] != ';' && d[n] != ' ' && n + 1 < sizeof c->path) n++;
            memcpy(c->path, d, n);
            c->path[n] = 0;
        } else if (!strncasecmp(attr, "secure", 6)) {
            c->secure = true;
        }
        attr = strchr(attr, ';');
    }
}

static bool domain_match(const char *cookie_domain, const char *host) {
    size_t cl = strlen(cookie_domain), hl = strlen(host);
    if (cl == hl) return !strncasecmp(cookie_domain, host, cl);
    if (cl < hl && host[hl - cl - 1] == '.' && !strncasecmp(cookie_domain, host + hl - cl, cl))
        return true;
    return false;
}

/* RFC 6265 path-match: /foo matches /foo and /foo/bar, never /foobar. */
static bool cookie_path_match(const char *cookie_path, const char *request_path) {
    size_t cl = strlen(cookie_path);
    if (!cl) return true;
    if (strncmp(request_path, cookie_path, cl) != 0) return false;
    if (!request_path[cl]) return true;
    if (cookie_path[cl - 1] == '/') return true;
    return request_path[cl] == '/';
}

static void cookie_header(browser_t *b, const url_t *u, char *out, size_t cap) {
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < b->ncookies; i++) {
        bcookie_t *c = &b->cookies[i];
        if (c->secure && !u->https) continue;
        if (!domain_match(c->domain, u->host)) continue;
        if (!cookie_path_match(c->path, u->path)) continue;
        int n = ksnprintf(out + used, cap - used, "%s%s=%s", used ? "; " : "",
                          c->name, c->value);
        if (n <= 0 || (size_t)n >= cap - used) break;
        used += (size_t)n;
    }
}

/* ------------------------------------------------------------ transport */

typedef struct {
    int      fd;
    tls_conn *tls;
} conn_t;

static int conn_send(void *ctx, const void *buf, size_t len) {
    conn_t *c = (conn_t *)ctx;
    long n = c->tls ? tls_write(c->tls, buf, len) : net_send(c->fd, buf, len);
    return n < 0 ? -1 : 0;
}

static long conn_recv(void *ctx, void *buf, size_t len, uint32_t timeout_ms) {
    conn_t *c = (conn_t *)ctx;
    return c->tls ? tls_read(c->tls, buf, len, timeout_ms)
                  : net_recv(c->fd, buf, len, timeout_ms);
}

typedef struct {
    int   status;
    char  content_type[64];
    char  final_url[256];
    char  err[96];
    char  cipher[48];
    char  location[256];
    size_t len;
    bool  secure, truncated, redirect;
} fetch_t;

static const char *find_hdr(const char *buf, size_t hlen, const char *name,
                            char *out, size_t cap) {
    size_t nlen = strlen(name);
    size_t i = 0;
    while (i < hlen) {
        size_t line = i;
        while (line < hlen && buf[line] != '\n') line++;
        size_t llen = line - i;
        if (llen > nlen && !strncasecmp(buf + i, name, nlen) && buf[i + nlen] == ':') {
            size_t v = i + nlen + 1;
            while (v < line && (buf[v] == ' ' || buf[v] == '\t')) v++;
            size_t e = v;
            while (e < line && buf[e] != '\r' && buf[e] != '\n') e++;
            size_t n = e - v;
            if (n >= cap) n = cap - 1;
            memcpy(out, buf + v, n);
            out[n] = 0;
            return out;
        }
        i = line + 1;
    }
    return NULL;
}

static size_t dechunk(char *b, size_t len) {
    size_t in = 0, out = 0;
    while (in < len) {
        size_t size = 0;
        int digits = 0;
        while (in < len && digits < 8) {
            char c = b[in];
            int v = (c >= '0' && c <= '9') ? c - '0' :
                    (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                    (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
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

static bool fetch_url(browser_t *b, const char *url_text, fetch_t *r,
                      char *out, size_t outcap, int depth) {
    memset(r, 0, sizeof *r);
    ksnprintf(r->final_url, sizeof r->final_url, "%s", url_text);
    if (depth > 5) { ksnprintf(r->err, sizeof r->err, "too many redirects"); return false; }
    url_t u;
    if (!url_parse(url_text, &u)) {
        ksnprintf(r->err, sizeof r->err, "only http:// and https:// are supported");
        return false;
    }
    if (!net_ready()) {
        ksnprintf(r->err, sizeof r->err, "no network adapter is up");
        return false;
    }
    uint8_t ip[4];
    bool literal = net_parse_ip(u.host, ip);
    if (!literal) {
        if (u.host[0] == '[') {
            ksnprintf(r->err, sizeof r->err, "IPv6 HTTP is not implemented");
            return false;
        }
        if (net_resolve(u.host, ip, 6000) < 0) {
            ksnprintf(r->err, sizeof r->err, "DNS lookup failed for %s", u.host);
            return false;
        }
    }
    int fd = net_socket(NET_TCP);
    if (fd < 0) { ksnprintf(r->err, sizeof r->err, "no free socket"); return false; }
    if (net_connect(fd, ip, u.port, 8000) < 0) {
        net_close(fd);
        ksnprintf(r->err, sizeof r->err, "connection to %s:%u failed", u.host, (unsigned)u.port);
        return false;
    }
    conn_t conn = { fd, NULL };
    if (u.https) {
        tls_io io = { conn_send, conn_recv, &conn };
        char terr[TLS_ERROR_MAX] = "";
        conn.tls = tls_connect(&io, u.host, terr, sizeof terr);
        if (!conn.tls) {
            net_close(fd);
            ksnprintf(r->err, sizeof r->err, "TLS failed: %s", terr[0] ? terr : "handshake error");
            return false;
        }
        r->secure = tls_authenticated(conn.tls);
        ksnprintf(r->cipher, sizeof r->cipher, "%s %s", tls_protocol(conn.tls),
                  tls_cipher_name(conn.tls));
    }
    char target[512], hosthdr[128], cookies[512];
    url_target(&u, target, sizeof target);
    url_host_header(&u, hosthdr, sizeof hosthdr);
    cookie_header(b, &u, cookies, sizeof cookies);
    char req[1024];
    int rl = ksnprintf(req, sizeof req,
        "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Spiral/1.1 (x86-64)\r\n"
        "Accept: text/html,application/xhtml+xml,image/*;q=0.8,*/*;q=0.5\r\n"
        "Accept-Encoding: gzip, deflate, identity\r\n"
        "Accept-Language: en\r\nConnection: close\r\n%s%s\r\n",
        target, hosthdr,
        cookies[0] ? "Cookie: " : "", cookies);
    if (rl <= 0 || (size_t)rl >= sizeof req) {
        if (conn.tls) tls_close(conn.tls);
        net_close(fd);
        ksnprintf(r->err, sizeof r->err, "request too long");
        return false;
    }
    long sent = conn.tls ? tls_write(conn.tls, req, (size_t)rl)
                         : net_send(fd, req, (size_t)rl);
    if (sent < 0) {
        if (conn.tls) tls_close(conn.tls);
        net_close(fd);
        ksnprintf(r->err, sizeof r->err, "could not send the request");
        return false;
    }

    char *raw = kmalloc(FETCH_MAX);
    if (!raw) {
        if (conn.tls) tls_close(conn.tls);
        net_close(fd);
        ksnprintf(r->err, sizeof r->err, "out of memory");
        return false;
    }
    size_t total = 0;
    for (;;) {
        if (total >= FETCH_MAX) { r->truncated = true; break; }
        long n = conn_recv(&conn, raw + total, FETCH_MAX - total, 6000);
        if (n < 0) break;
        if (n == 0) break;
        total += (size_t)n;
        if (b->pump) b->pump(b->pump_ctx);
    }
    if (conn.tls) tls_close(conn.tls);
    net_close(fd);
    if (!total) {
        kfree(raw);
        ksnprintf(r->err, sizeof r->err, "no response from the server");
        return false;
    }

    size_t hend = 0;
    bool found = false;
    for (size_t i = 0; i + 3 < total; i++) {
        if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
            hend = i + 4;
            found = true;
            break;
        }
    }
    if (!found) {
        kfree(raw);
        ksnprintf(r->err, sizeof r->err, "malformed HTTP response");
        return false;
    }
    if (total < 12 || strncmp(raw, "HTTP/", 5)) {
        kfree(raw);
        ksnprintf(r->err, sizeof r->err, "not an HTTP response");
        return false;
    }
    const char *sp = raw;
    while (sp < raw + hend && *sp != ' ') sp++;
    r->status = (int)strtol(sp + 1, NULL, 10);
    if (r->status < 100 || r->status > 599) {
        kfree(raw);
        ksnprintf(r->err, sizeof r->err, "invalid HTTP status");
        return false;
    }
    char tmp[128];
    if (find_hdr(raw, hend, "Content-Type", tmp, sizeof tmp))
        ksnprintf(r->content_type, sizeof r->content_type, "%s", tmp);
    bool chunked = find_hdr(raw, hend, "Transfer-Encoding", tmp, sizeof tmp) &&
                   strstr(tmp, "chunked");
    long clen = -1;
    if (find_hdr(raw, hend, "Content-Length", tmp, sizeof tmp))
        clen = strtol(tmp, NULL, 10);
    char enc[48] = "";
    find_hdr(raw, hend, "Content-Encoding", enc, sizeof enc);
    if (find_hdr(raw, hend, "Location", tmp, sizeof tmp))
        ksnprintf(r->location, sizeof r->location, "%s", tmp);

    /* Store cookies before the body is moved. */
    size_t scan = 0;
    while (scan < hend) {
        size_t line = scan;
        while (line < hend && raw[line] != '\n') line++;
        if (line > scan + 11 && !strncasecmp(raw + scan, "Set-Cookie:", 11)) {
            char sc[256];
            size_t n = line - (scan + 11);
            if (n >= sizeof sc) n = sizeof sc - 1;
            memcpy(sc, raw + scan + 11, n);
            sc[n] = 0;
            cookie_store(b, sc, u.host, u.https);
        }
        scan = line + 1;
    }

    if (r->status >= 300 && r->status < 400 && r->location[0]) {
        char next[512];
        if (url_resolve(url_text, r->location, next, sizeof next)) {
            kfree(raw);
            r->redirect = true;
            ksnprintf(r->final_url, sizeof r->final_url, "%s", next);
            return fetch_url(b, next, r, out, outcap, depth + 1);
        }
    }

    char *body = raw + hend;
    size_t blen = total - hend;
    if (chunked) blen = dechunk(body, blen);
    if (clen >= 0 && blen > (size_t)clen) blen = (size_t)clen;

    size_t outlen = blen;
    if (enc[0]) {
        size_t got = 0;
        bool ok = false;
        if (strstr(enc, "gzip")) ok = image_inflate_gzip((uint8_t *)body, blen,
                                                         (uint8_t *)out, outcap, &got);
        else if (strstr(enc, "deflate")) ok = image_inflate_zlib((uint8_t *)body, blen,
                                                                 (uint8_t *)out, outcap, &got);
        if (enc[0] && !ok && (strstr(enc, "gzip") || strstr(enc, "deflate"))) {
            kfree(raw);
            ksnprintf(r->err, sizeof r->err, "could not decode the response (%s)", enc);
            return false;
        }
        if (ok) outlen = got;
    }
    if (enc[0] == 0 || (!strstr(enc, "gzip") && !strstr(enc, "deflate"))) {
        if (blen > outcap) { blen = outcap; r->truncated = true; }
        memcpy(out, body, blen);
        outlen = blen;
    }
    kfree(raw);
    r->len = outlen;
    return true;
}

/* ---------------------------------------------------------------- pages */

static btab_t *cur_tab(browser_t *b) { return &b->tabs[b->active]; }

static layout_page *tab_page(browser_t *b, int idx) {
    if (idx < 0 || idx >= BROWSER_TABS) return NULL;
    if (!b->tabs[idx].page) {
        b->tabs[idx].page = layout_new();
        if (b->tabs[idx].page) b->tabs[idx].page->layout_w = 0;
        b->tabs[idx].zoom = 100;
    }
    return b->tabs[idx].page;
}

static void hist_push(btab_t *t, const char *url) {
    if (!url || !url[0]) return;
    if (t->hist_at >= 0 && !strcmp(t->hist[t->hist_at], url)) return;
    if (t->hist_at + 1 < t->nhist) t->nhist = t->hist_at + 1;
    if (t->nhist >= 12) {
        memmove(t->hist[0], t->hist[1], sizeof t->hist[0] * 11);
        t->nhist = 11;
        t->hist_at = 10;
    }
    ksnprintf(t->hist[t->nhist], sizeof t->hist[0], "%s", url);
    t->nhist++;
    t->hist_at = t->nhist - 1;
}

static void global_history(browser_t *b, const char *url, const char *title) {
    if (!url || !url[0]) return;
    if (b->nhistory && !strcmp(b->history[b->nhistory - 1], url)) return;
    if (b->nhistory >= 64) {
        memmove(b->history[0], b->history[1], sizeof b->history[0] * 63);
        b->nhistory = 63;
    }
    ksnprintf(b->history[b->nhistory], sizeof b->history[0], "%s", url);
    b->nhistory++;
    (void)title;
    save_lines("/home/user/.browser/history", b->history, b->nhistory);
}

static void layout_current(browser_t *b) {
    btab_t *t = cur_tab(b);
    layout_page *p = t->page;
    if (!p) return;
    int css_w = b->viewport_w * 100 / (t->zoom ? t->zoom : 100);
    if (css_w < 200) css_w = 200;
    if (css_w > BROWSER_VIEWPORT_MAX * 3) css_w = BROWSER_VIEWPORT_MAX * 3;
    page_layout(p, css_w);
    int maxscroll = p->content_h * t->zoom / 100 - b->viewport_h;
    if (maxscroll < 0) maxscroll = 0;
    if (t->scroll > maxscroll) t->scroll = maxscroll;
    if (t->scroll < 0) t->scroll = 0;
    browser_update_view(b);
}

static void title_from_page(browser_t *b) {
    btab_t *t = cur_tab(b);
    if (!t->page) return;
    const char *title = t->page->doc.title_text;
    if (title && title[0]) ksnprintf(t->title, sizeof t->title, "%s", title);
    else {
        url_t u;
        if (url_parse(t->url, &u)) ksnprintf(t->title, sizeof t->title, "%s", u.host);
        else ksnprintf(t->title, sizeof t->title, "%s", t->url[0] ? t->url : "New tab");
    }
}

static void escape_html(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (; *in && o + 8 < cap; in++) {
        if (*in == '<') { memcpy(out + o, "&lt;", 4); o += 4; }
        else if (*in == '>') { memcpy(out + o, "&gt;", 4); o += 4; }
        else if (*in == '&') { memcpy(out + o, "&amp;", 5); o += 5; }
        else if (*in == '"') { memcpy(out + o, "&quot;", 6); o += 6; }
        else out[o++] = *in;
    }
    out[o] = 0;
}

static void show_error(browser_t *b, const char *url, const char *msg) {
    btab_t *t = cur_tab(b);
    t->failed = true;
    t->secure = false;
    ksnprintf(t->status, sizeof t->status, "%s", msg);
    char safe[256], html[1400];
    escape_html(msg, safe, sizeof safe);
    char usafe[256];
    escape_html(url, usafe, sizeof usafe);
    ksnprintf(html, sizeof html,
        "<!doctype html><html><head><title>Cannot open page</title>"
        "<style>body{margin:24px;background:#f7f6f2;color:#232323}"
        "h1{font-size:24px;margin:0 0 12px 0}div.box{background:#ffffff;"
        "border-top-width:1px;border-bottom-width:1px;border-left-width:1px;"
        "border-right-width:1px;border-color:#d5d2ca;padding:16px}"
        "p{margin:8px 0}.url{color:#666666;font-family:monospace}</style></head><body>"
        "<div class=\"box\"><h1>This page could not be loaded</h1>"
        "<p class=\"url\">%s</p><p>%s</p>"
        "<p>Check the address, the adapter in the Network window, and whether the "
        "site answers over HTTPS. Use Back to return to the previous page.</p>"
        "</div></body></html>", usafe, safe);
    browser_load_local(b, html, url);
    ksnprintf(t->status, sizeof t->status, "%s", msg);
    t->failed = true;
    browser_update_view(b);
}

static void navigate(browser_t *b, const char *url, bool push);

static const char *start_page(void) {
    static char html[4096];
    ksnprintf(html, sizeof html,
        "<!doctype html><html><head><title>Spiral Start</title>"
        "<style>body{margin:0;background:#0d1522;color:#e8eef7}"
        "header{padding:28px 32px;background:#132238}"
        "h1{font-size:32px;margin:0 0 6px 0;color:#a8dcff}header p{margin:0;color:#8fa3ba}"
        ".wrap{padding:24px 32px}.cards{display:flex;gap:12px}"
        ".card{background:#17263c;padding:14px;width:200px;border-radius:6px;"
        "border-top-width:1px;border-left-width:1px;border-right-width:1px;"
        "border-bottom-width:1px;border-color:#2c4260}"
        ".card h2{font-size:16px;margin:0 0 6px 0;color:#ffffff}.card p{margin:0;color:#9fb2c8}"
        "a{color:#7fc8ff}.small{color:#7e90a6;font-size:13px}"
        "input{border-color:#33506f;background:#0b1220;color:#ffffff;width:300px}"
        "button{background:#22405f;color:#ffffff;border-color:#3a5f86}"
        "</style></head><body>"
        "<header><h1>Spiral Browser</h1><p>A graphical web browser running on SPIRAL's own "
        "kernel, network stack and TLS client.</p></header>"
        "<div class=\"wrap\"><div class=\"cards\">"
        "<div class=\"card\"><h2>Test pages</h2><p><a href=\"https://example.com/\">example.com</a>"
        "<br><a href=\"https://www.wikipedia.org/\">Wikipedia</a></p></div>"
        "<div class=\"card\"><h2>Local server</h2><p><a href=\"http://127.0.0.1:8080/\">"
        "127.0.0.1:8080</a><br><span class=\"small\">Start it in Network</span></p></div>"
        "<div class=\"card\"><h2>Search</h2><p>Type words in the address bar to search the "
        "web.</p></div></div>"
        "<p class=\"small\">Ctrl+F finds text, Ctrl+D bookmarks, Ctrl+T/W tabs, "
        "Ctrl+R or F5 reloads, +/- zooms.</p></div></body></html>");
    return html;
}

void browser_load_local(browser_t *b, const char *html, const char *label) {
    btab_t *t = cur_tab(b);
    b->focus = NULL;
    layout_page *p = tab_page(b, b->active);
    if (!p) return;
    ksnprintf(t->url, sizeof t->url, "%s", label ? label : "");
    t->cipher[0] = 0;
    b->find_y = -1;
    b->find_pos = b->find_total = 0;
    kfree(t->source);
    t->source_len = strlen(html);
    t->source = t->source_len ? kmalloc(t->source_len) : NULL;
    if (t->source) memcpy(t->source, html, t->source_len);
    page_load(p, html, strlen(html), "https://spiral.local/");
    layout_current(b);
    title_from_page(b);
    t->failed = false;
    browser_update_view(b);
}

static void navigate(browser_t *b, const char *url_text, bool push) {
    btab_t *t = cur_tab(b);
    layout_page *p = tab_page(b, b->active);
    if (!p) return;
    ksnprintf(t->status, sizeof t->status, "Loading %s ...", url_text);
    b->focus = NULL;
    b->find_pos = b->find_total = 0;
    b->find_y = -1;
    t->failed = false;
    t->loading = true;
    browser_update_view(b);
    if (b->pump) b->pump(b->pump_ctx);

    fetch_t r;
    if (!fetch_url(b, url_text, &r, b->body, BODY_MAX, 0)) {
        show_error(b, url_text, r.err[0] ? r.err : "request failed");
        return;
    }
    if (push) {
        hist_push(t, r.final_url);
        global_history(b, r.final_url, "");
    }
    ksnprintf(t->url, sizeof t->url, "%s", r.final_url);
    t->secure = r.secure;
    ksnprintf(t->cipher, sizeof t->cipher, "%s", r.cipher);
    b->find_y = -1;
    kfree(t->source);
    t->source_len = r.len;
    t->source = r.len ? kmalloc(r.len) : NULL;
    if (t->source) memcpy(t->source, b->body, r.len);
    b->body_len = r.len;
    ksnprintf(b->body_url, sizeof b->body_url, "%s", r.final_url);
    ksnprintf(b->body_ct, sizeof b->body_ct, "%s", r.content_type);

    if (!page_load(p, b->body, r.len, r.final_url)) {
        show_error(b, r.final_url, "the page could not be parsed");
        return;
    }

    /* Stylesheets before layout: a page with external CSS must not flash
     * unstyled and then reflow differently from the final result. */
    int nstyle = page_style_links(p);
    for (int i = 0; i < nstyle && i < 4; i++) {
        const char *href = page_style_link(p, i);
        if (!href) continue;
        char *css = kmalloc(CSS_MAX);
        if (!css) break;
        fetch_t cr;
        if (fetch_url(b, href, &cr, css, CSS_MAX, 0) && cr.len) {
            page_add_css(p, css, cr.len);
        } else {
            p->errors++;
        }
        kfree(css);
    }

    /* Images, decoded before layout so intrinsic sizes are real. */
    int nimg = page_image_count(p);
    long image_bytes = 0;
    for (int i = 0; i < nimg; i++) {
        const char *src = page_image_url(p, i);
        if (!src || image_bytes > 6 * 1024 * 1024) { page_image_failed(p, i); continue; }
        char *buf = kmalloc(FETCH_MAX);
        if (!buf) { page_image_failed(p, i); continue; }
        fetch_t ir;
        if (fetch_url(b, src, &ir, buf, FETCH_MAX, 0) && ir.len) {
            image_t img;
            memset(&img, 0, sizeof img);
            if (image_decode((const uint8_t *)buf, ir.len, &img) == IMAGE_OK) {
                image_bytes += (long)img.w * img.h * 4;
                page_image_set(p, i, &img);
            } else {
                page_image_failed(p, i);
                p->errors++;
            }
        } else {
            page_image_failed(p, i);
        }
        kfree(buf);
    }

    layout_current(b);
    title_from_page(b);
    if (r.status != 200) {
        ksnprintf(t->status, sizeof t->status, "HTTP %d - %lu bytes%s", r.status,
                  (unsigned long)r.len, r.truncated ? " (truncated)" : "");
    } else {
        ksnprintf(t->status, sizeof t->status, "HTTP 200 - %lu bytes - %s",
                  (unsigned long)r.len,
                  r.content_type[0] ? r.content_type : "unknown type");
    }
    if (p->errors)
        ksnprintf(t->status + strlen(t->status), sizeof t->status - strlen(t->status),
                  " - %d resource(s) failed", p->errors);
    t->loading = false;
    browser_update_view(b);
}

void browser_go(browser_t *b, const char *input) {
    if (!b || !input) return;
    while (*input == ' ') input++;
    if (!*input) return;
    char url[512];
    if (!strncmp(input, "about:start", 11)) { browser_home(b); return; }
    if (url_looks_like_query(input)) {
        char q[256], enc[512];
        ksnprintf(q, sizeof q, "%s", input);
        url_encode(q, enc, sizeof enc);
        ksnprintf(url, sizeof url, "%s%s", b->search, enc);
    } else if (!strncmp(input, "http://", 7) || !strncmp(input, "https://", 8)) {
        ksnprintf(url, sizeof url, "%s", input);
    } else {
        ksnprintf(url, sizeof url, "https://%s", input);
    }
    navigate(b, url, true);
}

void browser_back(browser_t *b) {
    btab_t *t = cur_tab(b);
    if (t->hist_at <= 0) return;
    t->hist_at--;
    navigate(b, t->hist[t->hist_at], false);
}

void browser_forward(browser_t *b) {
    btab_t *t = cur_tab(b);
    if (t->hist_at + 1 >= t->nhist) return;
    t->hist_at++;
    navigate(b, t->hist[t->hist_at], false);
}

void browser_reload(browser_t *b) {
    btab_t *t = cur_tab(b);
    if (!t->url[0]) { browser_home(b); return; }
    navigate(b, t->url, false);
}

void browser_home(browser_t *b) {
    btab_t *t = cur_tab(b);
    t->scroll = 0;
    browser_load_local(b, start_page(), "about:start");
    t->url[0] = 0;
    t->title[0] = 0;
    ksnprintf(t->title, sizeof t->title, "Start page");
    browser_update_view(b);
}

void browser_new_tab(browser_t *b) {
    if (b->ntab >= BROWSER_TABS) {
        ksnprintf(cur_tab(b)->status, sizeof cur_tab(b)->status,
                  "Three tabs is the limit (bounded memory)");
        browser_update_view(b);
        return;
    }
    int idx = b->ntab++;
    b->focus = NULL;
    memset(&b->tabs[idx], 0, sizeof b->tabs[idx]);
    b->tabs[idx].zoom = 100;
    b->tabs[idx].hist_at = -1;
    b->active = idx;
    browser_home(b);
}

void browser_close_tab(browser_t *b) {
    b->focus = NULL;
    if (b->ntab <= 1) { browser_home(b); return; }
    if (b->tabs[b->active].page) layout_free(b->tabs[b->active].page);
    kfree(b->tabs[b->active].source);
    memmove(&b->tabs[b->active], &b->tabs[b->active + 1],
            sizeof b->tabs[0] * (size_t)(b->ntab - b->active - 1));
    b->ntab--;
    memset(&b->tabs[b->ntab], 0, sizeof b->tabs[0]);
    if (b->active >= b->ntab) b->active = b->ntab - 1;
    browser_update_view(b);
}

void browser_select_tab(browser_t *b, int idx) {
    if (idx < 0 || idx >= b->ntab || idx == b->active) return;
    b->active = idx;
    b->focus = NULL;
    browser_update_view(b);
}

void browser_set_viewport(browser_t *b, int w, int h) {
    if (!b) return;
    if (w < 120) w = 120;
    if (h < 80) h = 80;
    if (w == b->viewport_w && h == b->viewport_h) return;
    b->viewport_w = w;
    b->viewport_h = h;
    layout_current(b);
}

void browser_set_pump(browser_t *b, void (*pump)(void *), void *ctx) {
    if (!b) return;
    b->pump = pump;
    b->pump_ctx = ctx;
}

static void browser_update_view(browser_t *b) {
    btab_t *t = cur_tab(b);
    browser_view_t *v = &b->view;
    memset(v, 0, sizeof *v);
    ksnprintf(v->url, sizeof v->url, "%s", t->url);
    ksnprintf(v->title, sizeof v->title, "%s", t->title[0] ? t->title : "New tab");
    ksnprintf(v->status, sizeof v->status, "%s", t->status);
    ksnprintf(v->cipher, sizeof v->cipher, "%s", t->secure ?
              (t->cipher[0] ? t->cipher : "TLS") : "");
    v->loading = t->loading;
    v->failed = t->failed;
    v->secure = t->secure;
    v->can_back = t->hist_at > 0;
    v->can_fwd = t->hist_at + 1 < t->nhist;
    v->tabs = b->ntab;
    v->active = b->active;
    v->zoom = t->zoom;
    v->scroll = t->scroll;
    v->content_h = t->page ? t->page->content_h : 0;
    v->viewport_w = b->viewport_w;
    v->viewport_h = b->viewport_h;
    v->find_open = b->find_open;
    v->find_pos = b->find_pos;
    v->find_total = b->find_total;
    v->marks = b->nmarks;
    v->downloads = b->ndownloads;
    for (int i = 0; i < b->ntab && i < BROWSER_TABS; i++) {
        const char *title = b->tabs[i].title[0] ? b->tabs[i].title : "New tab";
        ksnprintf(v->tab_title[i], sizeof v->tab_title[i], "%s", title);
    }
}

const browser_view_t *browser_view(browser_t *b) { return b ? &b->view : NULL; }

/* --------------------------------------------------------- interaction */

static dom_node *ancestor_link(layout_page *p, dom_node *n) {
    for (dom_node *a = n; a; a = a->parent)
        if (a->type == DOM_ELEMENT && !strcmp(a->tag, "a") &&
            dom_attr_get(&p->doc, a, "href"))
            return a;
    return NULL;
}

void browser_click(browser_t *b, int x, int y) {
    btab_t *t = cur_tab(b);
    layout_page *p = t->page;
    if (!p || !p->ready) return;
    layout_form *fm = page_form_at(p, x, y, t->scroll, t->zoom);
    if (fm) {
        b->focus = &p->doc.nodes[fm->node];
        ksnprintf(t->status, sizeof t->status, "Editing a form field - type, then press Enter");
        browser_update_view(b);
        return;
    }
    dom_node *n = page_node_at(p, x, y, t->scroll, t->zoom);
    dom_node *a = ancestor_link(p, n);
    if (a) {
        const char *href = dom_attr_get(&p->doc, a, "href");
        char abs[512];
        if (href && url_resolve(t->url[0] ? t->url : p->page_url, href, abs, sizeof abs)) {
            b->focus = NULL;
            navigate(b, abs, true);
        }
        return;
    }
    b->focus = NULL;
}

void browser_wheel(browser_t *b, int delta) {
    btab_t *t = cur_tab(b);
    if (!t->page) return;
    t->scroll -= delta * 40;
    int maxscroll = t->page->content_h * t->zoom / 100 - b->viewport_h;
    if (maxscroll < 0) maxscroll = 0;
    if (t->scroll > maxscroll) t->scroll = maxscroll;
    if (t->scroll < 0) t->scroll = 0;
    browser_update_view(b);
}

void browser_scroll_to(browser_t *b, int y) {
    btab_t *t = cur_tab(b);
    t->scroll = y < 0 ? 0 : y;
    int maxscroll = t->page ? t->page->content_h * t->zoom / 100 - b->viewport_h : 0;
    if (maxscroll < 0) maxscroll = 0;
    if (t->scroll > maxscroll) t->scroll = maxscroll;
    browser_update_view(b);
}

void browser_zoom(browser_t *b, int step) {
    btab_t *t = cur_tab(b);
    int z = t->zoom ? t->zoom : 100;
    if (step > 0) z = z == 100 ? 200 : z == 200 ? 300 : 100;
    else z = z == 300 ? 200 : z == 200 ? 100 : 300;
    t->zoom = z;
    layout_current(b);
}

static void field_append(browser_t *b, dom_node *field, const char *add) {
    layout_page *p = cur_tab(b)->page;
    if (!p || !field) return;
    const char *old = dom_attr_get(&p->doc, field, "value");
    char buf[192];
    ksnprintf(buf, sizeof buf, "%s%s", old ? old : "", add);
    dom_attr_set(&p->doc, field, "value", buf);
}

static void field_backspace(browser_t *b, dom_node *field) {
    layout_page *p = cur_tab(b)->page;
    if (!p || !field) return;
    const char *old = dom_attr_get(&p->doc, field, "value");
    char buf[192];
    ksnprintf(buf, sizeof buf, "%s", old ? old : "");
    size_t n = strlen(buf);
    if (n) buf[n - 1] = 0;
    dom_attr_set(&p->doc, field, "value", buf);
}

void browser_type(browser_t *b, char c) {
    if (!b->focus) return;
    char s[2] = { c, 0 };
    field_append(b, b->focus, s);
}

void browser_key(browser_t *b, const in_event *ev) {
    btab_t *t = cur_tab(b);
    if (b->focus && t->page) {
        if (ev->type == IN_CHAR) { browser_type(b, ev->ch); return; }
        if (ev->type == IN_BACKSPACE) { field_backspace(b, b->focus); return; }
        if (ev->type == IN_ESC) { b->focus = NULL; return; }
        if (ev->type == IN_ENTER) {
            char action[512], query[512];
            if (page_form_submit(t->page, b->focus, action, sizeof action,
                                 query, sizeof query)) {
                char full[1024];
                if (query[0]) ksnprintf(full, sizeof full, "%s%s%s", action,
                                       strchr(action, '?') ? "&" : "?", query);
                else ksnprintf(full, sizeof full, "%s", action);
                b->focus = NULL;
                navigate(b, full, true);
            } else {
                ksnprintf(t->status, sizeof t->status,
                          "This form uses POST or has no action; not supported");
                browser_update_view(b);
            }
            return;
        }
        return;
    }
    switch (ev->type) {
    case IN_UP: browser_wheel(b, 1); break;
    case IN_DOWN: browser_wheel(b, -1); break;
    case IN_HOME: browser_scroll_to(b, 0); break;
    case IN_END: browser_scroll_to(b, t->page ? t->page->content_h : 0); break;
    case IN_LEFT: browser_back(b); break;
    case IN_RIGHT: browser_forward(b); break;
    case IN_ENTER: browser_reload(b); break;
    default: break;
    }
}

void browser_paint(browser_t *b, int x, int y, int w, int h) {
    btab_t *t = cur_tab(b);
    if (!t->page) {
        gfx_fill(x, y, w, h, 0xf7f6f2);
        ui_text(x + 12, y + 12, "Loading page ...", 17, 0x333333, 1, 2);
        return;
    }
    page_paint(t->page, x, y, w, h, t->scroll, t->zoom);
    if (b->find[0] && b->find_y >= 0) {
        int zoom = t->zoom ? t->zoom : 100;
        int py = y + (b->find_y - t->scroll) * zoom / 100;
        int ph = (b->find_h > 0 ? b->find_h : 16) * zoom / 100 + 2;
        int px = x + b->find_x * zoom / 100 - 2;
        int pw = (b->find_w > 0 ? b->find_w : 8) * zoom / 100 + 4;
        if (px < x) px = x + 1;
        if (px + pw > x + w) pw = x + w - px;
        if (pw > 2 && py + ph > y && py < y + h) {
            int top = py < y ? y : py;
            int bottom = py + ph > y + h ? y + h : py + ph;
            gfx_fill(px, top, pw, 2, 0xf2c14e);
            gfx_fill(px, bottom - 2, pw, 2, 0xf2c14e);
            gfx_fill(px, top, 2, bottom - top, 0xf2c14e);
            gfx_fill(px + pw - 2, top, 2, bottom - top, 0xf2c14e);
        }
    }
}

/* ---------------------------------------------------------------- find */

void browser_find_open(browser_t *b, bool open) {
    b->find_open = open;
    if (!open) {
        b->find_pos = b->find_total = 0;
        b->find[0] = 0;
        b->find_y = -1;
    }
    browser_update_view(b);
}

void browser_find_set(browser_t *b, const char *needle) {
    ksnprintf(b->find, sizeof b->find, "%s", needle ? needle : "");
    b->find_pos = 0;
    b->find_total = 0;
    b->find_y = -1;
    browser_find_next(b);
}

void browser_find_next(browser_t *b) {
    btab_t *t = cur_tab(b);
    if (!b->find[0] || !t->page) return;
    int x = 0, y = 0, w = 0, h = 0, index = 0, total = 0;
    dom_node *n = page_find_at(t->page, b->find, b->find_pos, &x, &y, &w, &h,
                               &index, &total);
    if (!n)                                    /* wrap to the first match */
        n = page_find_at(t->page, b->find, 0, &x, &y, &w, &h, &index, &total);
    if (!n) {
        ksnprintf(t->status, sizeof t->status, "No match for \"%s\"", b->find);
        b->find_total = 0;
        b->find_pos = 0;
        b->find_y = -1;
        browser_update_view(b);
        return;
    }
    int zoom = t->zoom ? t->zoom : 100;
    int target = y * zoom / 100 - 30;
    if (target < 0) target = 0;
    t->scroll = target;
    b->find_total = total;
    b->find_pos = index + 1;
    b->find_x = x;
    b->find_y = y;
    b->find_w = w;
    b->find_h = h;
    ksnprintf(t->status, sizeof t->status, "\"%s\": match %d of %d",
              b->find, b->find_pos, total);
    browser_update_view(b);
}


/* ------------------------------------------------- bookmarks/downloads */

bool browser_bookmarked(browser_t *b) {
    btab_t *t = cur_tab(b);
    for (int i = 0; i < b->nmarks; i++)
        if (!strcmp(b->marks[i].url, t->url)) return true;
    return false;
}

void browser_toggle_bookmark(browser_t *b) {
    btab_t *t = cur_tab(b);
    if (!t->url[0]) return;
    for (int i = 0; i < b->nmarks; i++) {
        if (!strcmp(b->marks[i].url, t->url)) {
            memmove(&b->marks[i], &b->marks[i + 1], sizeof b->marks[0] * (size_t)(b->nmarks - i - 1));
            b->nmarks--;
            save_state(b);
            browser_update_view(b);
            return;
        }
    }
    if (b->nmarks >= 32) return;
    ksnprintf(b->marks[b->nmarks].url, sizeof b->marks[0].url, "%s", t->url);
    ksnprintf(b->marks[b->nmarks].title, sizeof b->marks[0].title, "%s",
              t->title[0] ? t->title : t->url);
    b->nmarks++;
    save_state(b);
    browser_update_view(b);
}

int browser_mark_count(browser_t *b) { return b ? b->nmarks : 0; }
const char *browser_mark_title(browser_t *b, int i) {
    if (!b || i < 0 || i >= b->nmarks) return "";
    return b->marks[i].title;
}
void browser_open_mark(browser_t *b, int i) {
    if (!b || i < 0 || i >= b->nmarks) return;
    browser_go(b, b->marks[i].url);
}

void browser_download(browser_t *b) {
    btab_t *t = cur_tab(b);
    if (!t->source || !t->source_len) {
        ksnprintf(t->status, sizeof t->status, "Nothing to download");
        browser_update_view(b);
        return;
    }
    ensure_dir();
    char name[96];
    const char *slash = strrchr(t->url, '/');
    ksnprintf(name, sizeof name, "%s", slash && slash[1] ? slash + 1 : "download.bin");
    for (char *p = name; *p; p++)
        if (*p == '?' || *p == ':' || *p == '*' || *p == '"' || *p == '<' ||
            *p == '>' || *p == '|' || *p == '\\') *p = '_';
    if (!name[0]) strcpy(name, "download.bin");
    if (b->ndownloads >= 16) {
        memmove(&b->downloads[0], &b->downloads[1], sizeof b->downloads[0] * 15);
        b->ndownloads = 15;
    }
    char path[192];
    ksnprintf(path, sizeof path, "/home/user/Downloads/%s", name);
    fs_node *f = fs_lookup(path);
    if (!f) fs_create(path, &f);
    if (f) {
        fs_truncate(f);
        fs_write(f, 0, t->source, t->source_len);
        ksnprintf(b->downloads[b->ndownloads].name, sizeof b->downloads[0].name, "%s", name);
        b->downloads[b->ndownloads].bytes = (int)t->source_len;
        b->ndownloads++;
        ksnprintf(t->status, sizeof t->status, "Saved %s (%lu bytes)",
                  path, (unsigned long)t->source_len);
    } else {
        ksnprintf(t->status, sizeof t->status, "Could not write %s", path);
    }
    browser_update_view(b);
}

const char *browser_download_name(browser_t *b, int i) {
    if (!b || i < 0 || i >= b->ndownloads) return "";
    return b->downloads[i].name;
}
int browser_download_count(browser_t *b) { return b ? b->ndownloads : 0; }

/* --------------------------------------------------------------- lifecycle */

browser_t *browser_new(void) {
    browser_t *b = kzalloc(sizeof *b);
    if (!b) return NULL;
    b->body = kmalloc(BODY_MAX);
    if (!b->body) { kfree(b); return NULL; }
    b->ntab = 1;
    b->active = 0;
    b->tabs[0].hist_at = -1;
    b->tabs[0].zoom = 100;
    b->viewport_w = 800;
    b->viewport_h = 560;
    ksnprintf(b->home, sizeof b->home, "about:start");
    ksnprintf(b->search, sizeof b->search, "https://html.duckduckgo.com/html/?q=");
    load_state(b);
    ensure_dir();
    browser_home(b);
    return b;
}

void browser_destroy(browser_t *b) {
    if (!b) return;
    for (int i = 0; i < b->ntab; i++) {
        if (b->tabs[i].page) layout_free(b->tabs[i].page);
        kfree(b->tabs[i].source);
    }
    kfree(b->body);
    kfree(b);
}

/* ------------------------------------------------------------ selftest */

static int br_fails;
static void br_check(bool ok, const char *name, char *detail, size_t cap) {
    if (!ok) {
        br_fails++;
        if (detail[0]) strncat(detail, ", ", cap - strlen(detail) - 1);
        strncat(detail, name, cap - strlen(detail) - 1);
    }
}

int browser_selftest(char *detail, size_t cap) {
    br_fails = 0;
    if (cap) detail[0] = 0;

    /* Chunked + gzip content coding, decoded by the same helpers the browser
     * uses.  The gzip fixture is a stored DEFLATE block, so the test does not
     * depend on an external compressor. */
    char chunked[] = "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
    size_t n = dechunk(chunked, strlen(chunked));
    br_check(n == 11 && !strncmp(chunked, "hello world", 11), "chunked decode", detail, cap);

    const char raw[] = "HTTP/1.1 302 Found\r\nLocation: /next\r\n"
                       "Content-Type: text/html; charset=utf-8\r\n\r\n";
    char hv[64];
    br_check(find_hdr(raw, strlen(raw), "Location", hv, sizeof hv) &&
             !strcmp(hv, "/next"), "header parse", detail, cap);
    br_check(find_hdr(raw, strlen(raw), "Content-Type", hv, sizeof hv) &&
             !strncmp(hv, "text/html", 9), "content type parse", detail, cap);

    uint8_t gz[64];
    const char *msg = "Spiral gzip test ok";
    size_t mlen = strlen(msg);
    memset(gz, 0, sizeof gz);
    gz[0] = 0x1F; gz[1] = 0x8B; gz[2] = 0x08; gz[3] = 0;
    size_t gp = 10;
    gz[gp++] = 0x01;                       /* final stored block */
    gz[gp++] = (uint8_t)(mlen & 0xFF);
    gz[gp++] = (uint8_t)(mlen >> 8);
    gz[gp++] = (uint8_t)(~mlen & 0xFF);
    gz[gp++] = (uint8_t)((~mlen >> 8) & 0xFF);
    memcpy(gz + gp, msg, mlen);
    gp += mlen;
    char plain[128];
    size_t got = 0;
    br_check(image_inflate_gzip(gz, gp + 8, (uint8_t *)plain, sizeof plain, &got) &&
             got == mlen && !strncmp(plain, msg, mlen), "gzip content coding", detail, cap);

    browser_t *b = browser_new();
    br_check(b != NULL, "browser create", detail, cap);
    if (!b) return br_fails;

    int marks_before = b->nmarks;
    browser_load_local(b, "<!doctype html><html><head><title>Local</title></head><body>"
        "<h1 id=\"top\">Browser test</h1><p>Some text for the find bar.</p>"
        "<p><a href=\"/next\">next page</a></p><img src=\"x.png\"></body></html>",
        "about:local");
    br_check(b->view.content_h > 0 && !strcmp(b->view.title, "Local"),
             "local page layout", detail, cap);
    br_check(b->tabs[0].page && b->tabs[0].page->nboxes > 3, "boxes present", detail, cap);

    browser_find_set(b, "find bar");
    br_check(b->view.find_total == 1, "find in page", detail, cap);

    browser_toggle_bookmark(b);
    br_check(b->nmarks == marks_before + 1 && browser_bookmarked(b),
             "bookmark toggle", detail, cap);
    browser_toggle_bookmark(b);
    br_check(b->nmarks == marks_before, "bookmark remove", detail, cap);

    /* Put the link-bearing page back in the tab that survived the tab test;
     * closing a tab moves the neighbour's page into the slot. */
    browser_load_local(b, "<!doctype html><html><head><title>Local</title></head><body>"
        "<h1>Browser test</h1><p>Some text for the find bar.</p>"
        "<p><a href=\"/next\">next page</a></p></body></html>", "about:local");
    int before = b->tabs[0].page->content_h;
    browser_zoom(b, 1);
    br_check(b->view.zoom == 200, "zoom step", detail, cap);
    br_check(b->tabs[0].page->layout_w < b->viewport_w, "zoom reflows narrower",
             detail, cap);
    browser_zoom(b, 1);
    br_check(b->view.zoom == 300, "zoom step 300", detail, cap);
    browser_zoom(b, 1);
    br_check(b->view.zoom == 100 && b->tabs[0].page->content_h == before,
             "zoom restores layout", detail, cap);

    browser_set_viewport(b, 320, 300);
    br_check(b->tabs[0].page->layout_w == 320, "viewport reflow", detail, cap);

    /* Link resolution in a page with a relative href. */
    dom_node *link = NULL;
    for (int i = 0; i < b->tabs[0].page->doc.nnodes; i++) {
        dom_node *n = &b->tabs[0].page->doc.nodes[i];
        if (n->type == DOM_ELEMENT && !strcmp(n->tag, "a")) { link = n; break; }
    }
    char abs[512];
    br_check(link && url_resolve("https://example.com/dir/page.html",
                                 dom_attr_get(&b->tabs[0].page->doc, link, "href"),
                                 abs, sizeof abs) &&
             !strcmp(abs, "https://example.com/next"), "relative link", detail, cap);

    browser_new_tab(b);
    br_check(b->ntab == 2 && b->active == 1, "new tab", detail, cap);
    browser_select_tab(b, 0);
    br_check(b->active == 0, "select tab", detail, cap);
    browser_close_tab(b);
    br_check(b->ntab == 1, "close tab", detail, cap);

    /* Find must cycle through all matches, not stay on the first. */
    browser_load_local(b, "<!doctype html><html><head><title>Find</title></head><body>"
        "<p>match one</p><p>match two</p><p>match three</p></body></html>",
        "about:find");
    browser_find_set(b, "match");
    br_check(b->find_total == 3 && b->find_pos == 1, "find first", detail, cap);
    browser_find_next(b);
    br_check(b->find_pos == 2, "find advances", detail, cap);
    browser_find_next(b);
    br_check(b->find_pos == 3, "find third", detail, cap);
    browser_find_next(b);
    br_check(b->find_pos == 1, "find wraps", detail, cap);

    /* Cookies: a site may not set a cookie for an unrelated domain, and a
     * path cookie must respect path boundaries. */
    b->ncookies = 0;
    cookie_store(b, "a=1; Domain=evil.example", "good.example", false);
    br_check(b->ncookies == 1 && strcmp(b->cookies[0].domain, "evil.example") != 0,
             "cookie domain rejected", detail, cap);
    cookie_store(b, "b=2; Domain=example.com", "www.example.com", false);
    br_check(b->ncookies == 2 && !strcmp(b->cookies[1].domain, "example.com"),
             "cookie parent domain", detail, cap);
    b->ncookies = 0;
    cookie_store(b, "c=3; Path=/foo", "example.com", false);
    url_t cu;
    char header[128];
    url_parse("https://example.com/foobar", &cu);
    cookie_header(b, &cu, header, sizeof header);
    br_check(!header[0], "cookie path boundary", detail, cap);
    url_parse("https://example.com/foo/bar", &cu);
    cookie_header(b, &cu, header, sizeof header);
    br_check(strstr(header, "c=3") != NULL, "cookie path match", detail, cap);

    /* Form focus must not survive a document or tab change. */
    b->focus = b->tabs[0].page ? b->tabs[0].page->doc.body : NULL;
    browser_load_local(b, "<html><body><p>reloaded</p></body></html>", "about:local2");
    br_check(b->focus == NULL, "focus cleared on load", detail, cap);

    /* Public suffixes must never become cookie domains. */
    b->ncookies = 0;
    cookie_store(b, "x=1; Domain=com", "example.com", false);
    br_check(b->ncookies == 1 && strcmp(b->cookies[0].domain, "com") != 0,
             "cookie public suffix rejected", detail, cap);
    b->ncookies = 0;
    cookie_store(b, "y=2; Domain=co.uk", "shop.co.uk", false);
    br_check(b->ncookies == 1 && strcmp(b->cookies[0].domain, "co.uk") != 0,
             "cookie multi-label suffix rejected", detail, cap);

    /* A download must save the active tab's document. */
    browser_load_local(b, "<html><body>alpha page</body></html>", "about:alpha");
    browser_new_tab(b);
    browser_load_local(b, "<html><body>beta page</body></html>", "about:beta");
    browser_download(b);
    fs_node *dl = fs_lookup("/home/user/Downloads/download.bin");
    char saved[64] = "";
    if (dl) fs_read(dl, 0, saved, sizeof saved - 1);
    br_check(dl && strstr(saved, "beta page") != NULL, "download active tab", detail, cap);

    browser_destroy(b);
    if (cap && !detail[0])
        strcpy(detail, "tabs, find cycle, zoom reflow, cookies, downloads, chunked+gzip, links ok");
    return br_fails;
}
