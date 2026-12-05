/* Spiral - application packages and registry */
#include "apps.h"
#include "compat.h"
#include "proc.h"
#include "store.h"

static app_entry_t apps[APPS_MAX];
static int app_count;

/* --------------------------------------------------------------- helpers */

static void copy_str(char *dst, size_t cap, const char *src) {
    if (!cap) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(dst, src, n);
    dst[n] = 0;
}

static void trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s + i, n - i + 1);
}

static void slugify(const char *name, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = name; *p && o + 1 < cap; p++) {
        char c = *p;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out[o++] = c;
        else if (o && out[o - 1] != '-') out[o++] = '-';
    }
    while (o && out[o - 1] == '-') o--;
    out[o] = 0;
    if (!o) copy_str(out, cap, "app");
}

/* Strip the last extension: hello.exe -> hello */
static void stem_of(const char *path, char *out, size_t cap) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *dot = strrchr(base, '.');
    if (!dot || dot == base) { copy_str(out, cap, base); return; }
    size_t n = (size_t)(dot - base);
    if (n >= cap) n = cap - 1;
    memcpy(out, base, n);
    out[n] = 0;
}

static const char *base_of(const char *path) {
    const char *base = strrchr(path, '/');
    return base ? base + 1 : path;
}

static bool text_line(const char *buf, size_t len, size_t *pos, char *line, size_t cap) {
    if (*pos >= len) return false;
    size_t i = 0;
    while (*pos < len && buf[*pos] != '\n' && i + 1 < cap) line[i++] = buf[(*pos)++];
    if (*pos < len && buf[*pos] == '\n') (*pos)++;
    line[i] = 0;
    return true;
}

static void load_manifest(const char *slug, const char *dir, app_entry_t *e) {
    memset(e, 0, sizeof *e);
    copy_str(e->slug, sizeof e->slug, slug);
    copy_str(e->name, sizeof e->name, slug);
    copy_str(e->category, sizeof e->category, "app");
    copy_str(e->platform, sizeof e->platform, "native");
    copy_str(e->runner, sizeof e->runner, "linux-elf");
    e->runnable = true;

    char path[160];
    ksnprintf(path, sizeof path, "%s/app.conf", dir);
    fs_node *f = fs_lookup(path);
    if (!f || f->type != FS_FILE || f->size > 8192) return;

    char *buf = kmalloc(f->size + 1);
    if (!buf) return;
    fs_read(f, 0, buf, f->size);
    buf[f->size] = 0;

    size_t pos = 0;
    char line[200];
    while (text_line(buf, f->size, &pos, line, sizeof line)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = line, *val = eq + 1;
        trim(key);
        trim(val);
        if (!strcmp(key, "name")) copy_str(e->name, sizeof e->name, val);
        else if (!strcmp(key, "exec")) copy_str(e->exec, sizeof e->exec, val);
        else if (!strcmp(key, "platform")) copy_str(e->platform, sizeof e->platform, val);
        else if (!strcmp(key, "runner")) copy_str(e->runner, sizeof e->runner, val);
        else if (!strcmp(key, "category")) copy_str(e->category, sizeof e->category, val);
        else if (!strcmp(key, "runnable")) e->runnable = (val[0] == '1');
        else if (!strcmp(key, "note")) copy_str(e->note, sizeof e->note, val);
    }
    kfree(buf);

    if (e->exec[0] && e->exec[0] != '/') {
        char rel[128];
        copy_str(rel, sizeof rel, e->exec);
        ksnprintf(e->exec, sizeof e->exec, "%s/%s", dir, rel);
    }
    if (!e->exec[0]) ksnprintf(e->exec, sizeof e->exec, "%s/%s", dir, slug);
    e->present = true;
}

void apps_init(void) {
    app_count = 0;
    fs_node *dir = fs_lookup("/apps");
    if (!dir || dir->type != FS_DIR) return;
    for (fs_node *d = dir->children; d && app_count < APPS_MAX; d = d->next) {
        if (d->type != FS_DIR) continue;
        char path[128];
        ksnprintf(path, sizeof path, "/apps/%s", d->name);
        load_manifest(d->name, path, &apps[app_count]);
        if (apps[app_count].present) app_count++;
    }
    /* Directory order is installation order; the launcher reads better sorted. */
    for (int i = 1; i < app_count; i++) {
        app_entry_t key = apps[i];
        int j = i - 1;
        while (j >= 0 && strcmp(apps[j].name, key.name) > 0) {
            apps[j + 1] = apps[j];
            j--;
        }
        apps[j + 1] = key;
    }
}

int apps_count(void) { return app_count; }

const app_entry_t *apps_at(int i) {
    if (i < 0 || i >= app_count) return NULL;
    return &apps[i];
}

const app_entry_t *apps_find(const char *slug) {
    if (!slug) return NULL;
    for (int i = 0; i < app_count; i++)
        if (!strcmp(apps[i].slug, slug)) return &apps[i];
    return NULL;
}

static void rm_tree(fs_node *n) {
    if (!n) return;
    if (n->type == FS_DIR) {
        fs_node *c = n->children;
        while (c) {
            fs_node *next = c->next;
            rm_tree(c);
            c = next;
        }
    }
    char path[256];
    if (fs_path(n, path, sizeof path) == 0 && strcmp(path, "/")) fs_unlink(path);
}

int apps_remove(const char *slug, stream_t *out, stream_t *err) {
    if (!slug || !*slug) { stream_printf(err, "usage: app remove NAME\n"); return 2; }
    char dir[128];
    ksnprintf(dir, sizeof dir, "/apps/%s", slug);
    fs_node *n = fs_lookup(dir);
    if (!n || n->type != FS_DIR) {
        stream_printf(err, "app: %s: not installed\n", slug);
        return 1;
    }
    rm_tree(n);
    apps_init();
    bool synced = store_sync(true);
    stream_printf(out, "removed %s%s\n", slug,
                  store_ready() ? (synced ? " (saved)" : " (disk write failed)") : "");
    return 0;
}

static int write_manifest(const char *dir, const char *name, const char *exe,
                          const ident_t *id, bool from_install) {
    char path[160];
    ksnprintf(path, sizeof path, "%s/app.conf", dir);
    fs_node *f = NULL;
    if (fs_create(path, &f) < 0 || !f) return -ENOMEM;
    fs_truncate(f);

    char body[640];
    int n = ksnprintf(body, sizeof body,
                      "name=%s\nexec=%s\nplatform=%s\nrunner=%s\ncategory=%s\n"
                      "runnable=%d\nnote=%s\n",
                      name, exe, id->name, id->runner, from_install ? "installed" : "demo",
                      id->runnable ? 1 : 0, id->detail);
    return fs_write(f, 0, body, (size_t)n) < 0 ? -EIO : 0;
}

int apps_install(const char *path, stream_t *out, stream_t *err) {
    if (!path || !*path) { stream_printf(err, "usage: app install FILE\n"); return 2; }
    fs_node *src = fs_lookup(path);
    if (!src || src->type != FS_FILE) {
        stream_printf(err, "app: %s: no such file\n", path);
        return 1;
    }
    ident_t id;
    identify_file(src, &id);
    if (!strcmp(id.runner, "none") || id.format == FMT_UNKNOWN) {
        stream_printf(err, "app: %s: %s is not an executable package\n", path, id.name);
        return 1;
    }

    char stem[48], slug[32], dir[96], dest[160], srcpath[256];
    stem_of(path, stem, sizeof stem);
    slugify(stem, slug, sizeof slug);
    if (!apps_find(slug) && apps_count() >= APPS_MAX) {
        stream_printf(err, "app: registry is full (%d packages); remove one first\n", APPS_MAX);
        return 1;
    }
    ksnprintf(dir, sizeof dir, "/apps/%s", slug);
    ksnprintf(dest, sizeof dest, "%s/%s", dir, base_of(path));
    if (src->size > 4u * 1024u * 1024u) {
        stream_printf(err, "app: %s is larger than the 4 MiB snapshot limit\n", path);
        return 1;
    }
    fs_path(src, srcpath, sizeof srcpath);

    if (fs_mkdir_p(dir) < 0) {
        stream_printf(err, "app: cannot create %s\n", dir);
        return 1;
    }
    fs_node *dst = NULL;
    if (!strcmp(srcpath, dest)) {
        dst = src;                  /* reinstalling in place: keep the binary */
    } else {
        if (fs_create(dest, &dst) < 0 || !dst) {
            stream_printf(err, "app: cannot create %s\n", dest);
            return 1;
        }
        fs_truncate(dst);
        /* Installed packages keep the source's mode (binaries are 0755); the
         * kernel now enforces the execute bit when it loads an image. */
        dst->mode = src->mode;
        dst->uid = src->uid;
        dst->gid = src->gid;
        uint8_t chunk[4096];
        size_t off = 0;
        while (off < src->size) {
            size_t n = src->size - off;
            if (n > sizeof chunk) n = sizeof chunk;
            if (fs_read(src, off, chunk, n) != (ssize_t)n ||
                fs_write(dst, off, chunk, n) != (ssize_t)n) {
                stream_printf(err, "app: write failed\n");
                return 1;
            }
            off += n;
        }
    }

    char disp_name[48];
    copy_str(disp_name, sizeof disp_name, stem);
    if (disp_name[0] >= 'a' && disp_name[0] <= 'z') disp_name[0] = (char)(disp_name[0] - 32);
    if (write_manifest(dir, disp_name, base_of(path), &id, true) < 0) {
        stream_printf(err, "app: cannot write manifest\n");
        return 1;
    }

    apps_init();
    bool synced = store_sync(true);
    stream_printf(out, "installed %s: %s (%s) -> %s\n", disp_name, id.name,
                  id.platform, dest);
    if (store_ready())
        stream_printf(out, "  saved to disk%s\n", synced ? "" : ": write failed");
    else
        stream_printf(out, "  no disk attached: install lives in RAM until reboot\n");
    if (!id.runnable)
        stream_printf(out, "  note: %s; it is catalogued but cannot be executed\n", id.detail);
    return 0;
}

int apps_run(const char *slug, int argc, char **argv, stream_t *in,
             stream_t *out, stream_t *err) {
    const app_entry_t *e = apps_find(slug);
    if (!e) {
        stream_printf(err, "app: %s: not installed (try 'app list')\n", slug ? slug : "");
        return 1;
    }
    if (!e->runnable) {
        stream_printf(err, "app: %s: %s\n", e->name,
                      e->note[0] ? e->note : "this package has no runner on this build");
        stream_printf(err, "app: inspected and catalogued, not executed\n");
        return 1;
    }
    fs_node *f = fs_lookup(e->exec);
    if (!f || f->type != FS_FILE) {
        stream_printf(err, "app: %s: missing %s\n", e->name, e->exec);
        return 1;
    }
    char *av[16];
    int n = 0;
    av[n++] = (char *)e->exec;
    for (int i = 0; i < argc && n < 15; i++) av[n++] = argv[i];
    char cmdline[256];
    size_t used = 0;
    for (int i = 0; i < n && used < sizeof cmdline - 1; i++)
        used += (size_t)ksnprintf(cmdline + used, sizeof cmdline - used, "%s%s",
                                  i ? " " : "", av[i]);
    int rc = proc_run(f, n, av, fs_root(), in, out, err, cmdline);
    return rc < 0 ? 1 : rc;
}

void apps_status(stream_t *out) {
    stream_printf(out, "apps: %d installed under /apps\n", app_count);
    if (!app_count) stream_printf(out, "  (none: 'app install FILE' adds one)\n");
    for (int i = 0; i < app_count; i++) {
        const app_entry_t *e = &apps[i];
        stream_printf(out, "  %-12s %-22s %-14s %s\n", e->slug, e->name,
                      e->platform, e->runnable ? e->runner : "inspect only");
    }
    stream_printf(out, "bundled: terminal, files, editor, system, sections\n");
}

int apps_selftest(stream_t *out) {
    int fails = 0;
    apps_init();
    bool found = app_count > 0;
    stream_printf(out, "  registry                   %s (%d apps)\n",
                  found ? "ok" : "FAIL", app_count);
    if (!found) fails++;

    const app_entry_t *lin = apps_find("linux-demo");
    bool linux_ok = lin && lin->runnable && fs_lookup(lin->exec) != NULL;
    stream_printf(out, "  linux package entry        %s\n", linux_ok ? "ok" : "FAIL");
    if (!linux_ok) fails++;

    /* Install a fresh copy of /bin/hello, run it, then clean up. */
    fs_node *src = fs_lookup("/bin/hello");
    bool install_ok = false, run_ok = false;
    if (src) {
        fs_node *tmp = NULL;
        if (fs_create("/tmp-selftest-app", &tmp) == 0 && tmp) {
            fs_truncate(tmp);
            fs_write(tmp, 0, src->data, src->size);
            if (apps_install("/tmp-selftest-app", stream_null(), stream_null()) == 0) {
                const app_entry_t *e = apps_find("tmp-selftest-app");
                install_ok = e && fs_lookup(e->exec) != NULL;
                if (install_ok) {
                    pipe_t *p = pipe_new(4096);
                    stream_t *so = stream_for_pipe(p);
                    int rc = apps_run("tmp-selftest-app", 0, NULL, stream_null(), so, so);
                    char buf[64];
                    size_t n = p ? pipe_read(p, buf, sizeof buf - 1) : 0;
                    buf[n] = 0;
                    run_ok = rc == 0 && strstr(buf, "hello") != NULL;
                    if (p) pipe_free(p);
                    kfree(so);
                }
            }
            fs_unlink("/tmp-selftest-app");
        }
    }
    stream_printf(out, "  install from image         %s\n", install_ok ? "ok" : "FAIL");
    if (!install_ok) fails++;
    stream_printf(out, "  run installed package      %s\n", run_ok ? "ok" : "FAIL");
    if (!run_ok) fails++;

    if (install_ok) apps_remove("tmp-selftest-app", stream_null(), stream_null());
    apps_init();
    return fails;
}
