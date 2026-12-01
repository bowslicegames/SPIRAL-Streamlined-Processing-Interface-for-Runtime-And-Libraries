/* Spiral - in-memory filesystem, initrd unpacker and streams */
#include "fs.h"
#include "desktop.h"

static fs_node *root;
static uint32_t next_inode = 1;

static fs_node *node_new(const char *name, fs_type type) {
    fs_node *n = kzalloc(sizeof *n);
    if (!n) return NULL;
    strncpy(n->name, name, FS_NAME_MAX - 1);
    n->type = type;
    n->inode = next_inode++;
    n->mode = (type == FS_DIR) ? 0755 : 0644;
    return n;
}

fs_node *fs_root(void) { return root; }

fs_node *fs_child(fs_node *dir, const char *name) {
    if (!dir || dir->type != FS_DIR) return NULL;
    for (fs_node *c = dir->children; c; c = c->next)
        if (!strcmp(c->name, name)) return c;
    return NULL;
}

static void add_child(fs_node *dir, fs_node *child) {
    child->parent = dir;
    child->next = NULL;
    if (!dir->children) {
        dir->children = child;
        return;
    }
    fs_node *t = dir->children;
    while (t->next) t = t->next;
    t->next = child;
}

fs_node *fs_lookup(const char *path) {
    return fs_resolve(root, path);
}

fs_node *fs_resolve(fs_node *cwd, const char *path) {
    if (!path) return NULL;
    fs_node *cur = (path[0] == '/') ? root : (cwd ? cwd : root);
    const char *p = path;

    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        size_t i = 0;
        char comp[FS_NAME_MAX];
        while (p[i] && p[i] != '/' && i < FS_NAME_MAX - 1) {
            comp[i] = p[i];
            i++;
        }
        comp[i] = 0;
        p += i;

        if (!strcmp(comp, ".")) continue;
        if (!strcmp(comp, "..")) {
            if (cur->parent) cur = cur->parent;
            continue;
        }
        if (cur->type != FS_DIR) return NULL;
        fs_node *c = fs_child(cur, comp);
        if (!c) return NULL;
        cur = c;
    }
    return cur;
}

static fs_node *resolve_parent(fs_node *cwd, const char *path, const char **leaf) {
    char tmp[256];
    strncpy(tmp, path, sizeof tmp - 1);
    tmp[sizeof tmp - 1] = 0;
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = 0;
    char *slash = strrchr(tmp, '/');
    if (!slash) {
        *leaf = path;
        return cwd ? cwd : root;
    }
    *slash = 0;
    const char *dirpath = tmp[0] ? tmp : "/";
    fs_node *dir = fs_resolve(cwd, dirpath);
    if (!dir || dir->type != FS_DIR) return NULL;
    *leaf = path + (slash - tmp) + 1;
    return dir;
}

static int fs_mkdir_p_at_impl(fs_node *cwd, const char *path) {
    char tmp[256];
    strncpy(tmp, path, sizeof tmp - 1);
    tmp[sizeof tmp - 1] = 0;

    fs_node *cur = (tmp[0] == '/') ? root : (cwd ? cwd : root);
    const char *p = tmp;
    char comp[FS_NAME_MAX];

    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        size_t i = 0;
        while (p[i] && p[i] != '/' && i < FS_NAME_MAX - 1) { comp[i] = p[i]; i++; }
        comp[i] = 0;
        p += i;
        if (!strcmp(comp, ".")) continue;
        if (!strcmp(comp, "..")) { if (cur->parent) cur = cur->parent; continue; }
        fs_node *c = fs_child(cur, comp);
        if (!c) {
            c = node_new(comp, FS_DIR);
            if (!c) return -ENOMEM;
            add_child(cur, c);
        } else if (c->type != FS_DIR) {
            return -ENOTDIR;
        }
        cur = c;
    }
    return 0;
}

int fs_mkdir_p(const char *path) { return fs_mkdir_p_at_impl(root, path); }
int fs_mkdir_at(fs_node *cwd, const char *path) { return fs_mkdir_p_at_impl(cwd, path); }

int fs_create_at(fs_node *cwd, const char *path, fs_node **out) {
    const char *leaf = NULL;
    fs_node *dir = resolve_parent(cwd, path, &leaf);
    if (!dir) return -ENOENT;
    if (!leaf || !*leaf) return -EINVAL;
    fs_node *existing = fs_child(dir, leaf);
    if (existing) {
        /* create is not truncate: >> and touch must preserve contents */
        if (existing->type != FS_FILE) return -EISDIR;
        if (out) *out = existing;
        return 0;
    }
    fs_node *n = node_new(leaf, FS_FILE);
    if (!n) return -ENOMEM;
    add_child(dir, n);
    if (out) *out = n;
    return 0;
}

int fs_create(const char *path, fs_node **out) { return fs_create_at(root, path, out); }

ssize_t fs_read(fs_node *n, size_t off, void *buf, size_t len) {
    if (!n) return -ENOENT;
    if (n->type != FS_FILE) return -EISDIR;
    if (off >= n->size) return 0;
    if (off + len > n->size) len = n->size - off;
    memcpy(buf, n->data + off, len);
    return (ssize_t)len;
}

ssize_t fs_write(fs_node *n, size_t off, const void *buf, size_t len) {
    if (!n) return -ENOENT;
    if (n->type != FS_FILE) return -EISDIR;
    size_t need = off + len;
    if (need < off) return -EINVAL;

    if (need > n->capacity) {
        size_t cap = n->capacity ? n->capacity : 64;
        while (cap < need) cap *= 2;
        uint8_t *nd = krealloc(n->data, cap);
        if (!nd) return -ENOMEM;
        n->data = nd;
        n->capacity = cap;
    }
    if (off > n->size) memset(n->data + n->size, 0, off - n->size);
    memcpy(n->data + off, buf, len);
    if (need > n->size) n->size = need;
    return (ssize_t)len;
}

int fs_truncate(fs_node *n) {
    if (!n || n->type != FS_FILE) return -EISDIR;
    n->size = 0;
    return 0;
}

int fs_unlink_at(fs_node *cwd, const char *path) {
    const char *leaf = NULL;
    fs_node *dir = resolve_parent(cwd, path, &leaf);
    if (!dir) return -ENOENT;
    fs_node *prev = NULL;
    for (fs_node *c = dir->children; c; prev = c, c = c->next) {
        if (!strcmp(c->name, leaf)) {
            if (c->type == FS_DIR && c->children) return -EACCES;
            if (prev) prev->next = c->next; else dir->children = c->next;
            kfree(c->data);
            kfree(c);
            return 0;
        }
    }
    return -ENOENT;
}

int fs_unlink(const char *path) { return fs_unlink_at(root, path); }

int fs_path(fs_node *n, char *buf, size_t cap) {
    if (!n || !cap) return -EINVAL;
    if (n == root) {
        strncpy(buf, "/", cap - 1);
        buf[cap - 1] = 0;
        return 0;
    }
    char tmp[512];
    tmp[0] = 0;
    if (n->parent && n->parent != root) {
        char parent[512];
        fs_path(n->parent, parent, sizeof parent);
        ksnprintf(tmp, sizeof tmp, "%s/%s", parent, n->name);
    } else {
        ksnprintf(tmp, sizeof tmp, "/%s", n->name);
    }
    strncpy(buf, tmp, cap - 1);
    buf[cap - 1] = 0;
    return 0;
}

void fs_list(fs_node *dir, void (*cb)(fs_node *, void *), void *arg) {
    if (!dir || dir->type != FS_DIR) return;
    for (fs_node *c = dir->children; c; c = c->next) cb(c, arg);
}

/* --------------------------------------------------------------- tarball */

static size_t parse_octal(const char *s, size_t n) {
    size_t v = 0;
    for (size_t i = 0; i < n && s[i]; i++) {
        if (s[i] < '0' || s[i] > '7') continue;
        v = v * 8 + (size_t)(s[i] - '0');
    }
    return v;
}

int tar_unpack(fs_node *dst, const void *data, size_t len) {
    const uint8_t *p = data;
    size_t off = 0;
    char name[256];
    int files = 0;

    while (off + 512 <= len) {
        const char *hdr = (const char *)(p + off);
        bool empty = true;
        for (int i = 0; i < 512; i++) if (hdr[i]) { empty = false; break; }
        if (empty) break;

        char prefix[156];
        memcpy(name, hdr, 100);
        name[100] = 0;
        memcpy(prefix, hdr + 345, 155);
        prefix[155] = 0;
        if (prefix[0]) {
            char joined[256];
            ksnprintf(joined, sizeof joined, "%s/%s", prefix, name);
            strncpy(name, joined, sizeof name - 1);
            name[sizeof name - 1] = 0;
        }

        size_t size = parse_octal(hdr + 124, 12);
        size_t fmode = parse_octal(hdr + 100, 8) & 0777;
        char type = hdr[156];
        off += 512;

        if (off + size > len) break;

        char *rel = name;
        while (*rel == '/') rel++;
        if (rel[0] == '.' && rel[1] == '/') rel += 2;

        if (type == '5' || (size == 0 && name[0] && name[strlen(name) - 1] == '/')) {
            fs_mkdir_p_at_impl(dst, rel);
        } else if (type == '0' || type == 0 || type == '7') {
            const char *slash = strrchr(rel, '/');
            if (slash) {
                char dir[256];
                size_t n = (size_t)(slash - rel);
                if (n >= sizeof dir) n = sizeof dir - 1;
                memcpy(dir, rel, n);
                dir[n] = 0;
                if (dir[0]) fs_mkdir_p_at_impl(dst, dir);
            }
            fs_node *f = NULL;
            if (fs_create_at(dst, rel, &f) == 0 && f) {
                if (fmode) f->mode = fmode;
                if (size) fs_write(f, 0, p + off, size);
                files++;
            }
        }
        off += ALIGN_UP(size, 512);
    }
    return files;
}

/* ---------------------------------------------------------------- streams */

pipe_t *pipe_new(size_t cap) {
    pipe_t *p = kzalloc(sizeof *p);
    if (!p) return NULL;
    p->buf = kmalloc(cap);
    if (!p->buf) { kfree(p); return NULL; }
    p->cap = cap;
    return p;
}

void pipe_free(pipe_t *p) {
    if (!p) return;
    kfree(p->buf);
    kfree(p);
}

#define PIPE_MAX (4u * 1024 * 1024)

ssize_t pipe_write(pipe_t *p, const void *buf, size_t len) {
    if (!p) return -EPIPE;
    if (p->len + len > p->cap) {
        size_t need = p->len + len;
        if (need > PIPE_MAX) need = PIPE_MAX;
        if (need > p->cap) {
            size_t ncap = p->cap ? p->cap : 4096;
            while (ncap < need) ncap *= 2;
            if (ncap > PIPE_MAX) ncap = PIPE_MAX;
            uint8_t *nb = kmalloc(ncap);
            if (!nb) return -ENOMEM;
            memcpy(nb, p->buf, p->len);
            kfree(p->buf);
            p->buf = nb;
            p->cap = ncap;
        }
    }
    if (p->len + len > p->cap) len = p->cap - p->len;
    if (!len) return -EPIPE;
    memcpy(p->buf + p->len, buf, len);
    p->len += len;
    return (ssize_t)len;
}

ssize_t pipe_read(pipe_t *p, void *buf, size_t len) {
    if (!p) return -EPIPE;
    size_t avail = p->len - p->rpos;
    if (len > avail) len = avail;
    memcpy(buf, p->buf + p->rpos, len);
    p->rpos += len;
    return (ssize_t)len;
}

size_t pipe_len(pipe_t *p) { return p ? p->len - p->rpos : 0; }

static stream_t console_stream = { .kind = STREAM_CONSOLE };
static stream_t null_stream = { .kind = STREAM_NULL };

stream_t *stream_console(void) { return &console_stream; }
stream_t *stream_null(void) { return &null_stream; }

stream_t *stream_for_file(fs_node *file) {
    stream_t *s = kzalloc(sizeof *s);
    if (!s) return NULL;
    s->kind = STREAM_FILE;
    s->file = file;
    return s;
}

stream_t *stream_for_pipe(pipe_t *pipe) {
    stream_t *s = kzalloc(sizeof *s);
    if (!s) return NULL;
    s->kind = STREAM_PIPE;
    s->pipe = pipe;
    return s;
}

/* A window-backed stream is how the desktop terminal captures shell output;
 * the sink lives in desktop.c and also mirrors to the serial console. */
stream_t *stream_for_window(void *ctx) {
    stream_t *s = kzalloc(sizeof *s);
    if (!s) return NULL;
    s->kind = STREAM_WINDOW;
    s->ctx = ctx;
    return s;
}

ssize_t stream_write(stream_t *s, const void *buf, size_t len) {
    if (!s) return -EBADF;
    switch (s->kind) {
    case STREAM_CONSOLE:
        console_write(buf, len);
        return (ssize_t)len;
    case STREAM_FILE:
        return fs_write(s->file, s->file->size, buf, len);
    case STREAM_PIPE:
        return pipe_write(s->pipe, buf, len);
    case STREAM_WINDOW:
        desktop_stream_write(s->ctx, buf, len);
        return (ssize_t)len;
    case STREAM_NULL:
    default:
        return (ssize_t)len;
    }
}

ssize_t stream_read(stream_t *s, void *buf, size_t len) {
    if (!s) return -EBADF;
    switch (s->kind) {
    case STREAM_CONSOLE: {
        char *out = buf;
        size_t i = 0;
        while (i + 1 < len) {
            in_event ev = input_get();
            if (ev.type == IN_ENTER) {
                console_putc('\n');
                break;
            }
            if (ev.type == IN_BACKSPACE) {
                if (i) { i--; console_puts("\b \b"); }
                continue;
            }
            if (ev.type == IN_CTRL_D) break;
            if (ev.type == IN_CHAR) {
                out[i++] = ev.ch;
                console_putc(ev.ch);
            }
        }
        if (len) out[i] = 0;
        return (ssize_t)i;
    }
    case STREAM_FILE: {
        ssize_t n = fs_read(s->file, s->off, buf, len);
        if (n > 0) s->off += (size_t)n;
        return n;
    }
    case STREAM_PIPE:
        return pipe_read(s->pipe, buf, len);
    case STREAM_NULL:
    default:
        return 0;
    }
}

int stream_printf(stream_t *s, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return n;
    size_t len = (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1;
    return (int)stream_write(s, tmp, len);
}

void fs_init(void) {
    memset(&console_stream, 0, sizeof console_stream);
    console_stream.kind = STREAM_CONSOLE;
    memset(&null_stream, 0, sizeof null_stream);
    null_stream.kind = STREAM_NULL;
    next_inode = 1;
    root = node_new("/", FS_DIR);
    fs_mkdir_p("/bin");
    fs_mkdir_p("/etc");
    fs_mkdir_p("/tmp");
    fs_mkdir_p("/apps");
    fs_mkdir_p("/docs");
}
