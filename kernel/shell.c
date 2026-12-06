/* Spiral - conch, the native shell */
#include "shell.h"
#include "installer.h"
#include "subsys.h"
#include "desktop.h"
#include "proc.h"
#include "compat.h"
#include "store.h"
#include "apps.h"
#include "block.h"
#include "net.h"
#include "net6.h"
#include "firewall.h"
#include "wifi.h"
#include "kthread.h"
#include "baseline.h"
#include "platform.h"

/* ------------------------------------------------------------------ state */

static fs_node *cwd;
static int last_status;
static bool exit_requested;

#define MAX_VARS 32
static struct { char name[40]; char value[200]; bool used; } vars[MAX_VARS];

#define MAX_ALIASES 16
static struct { char name[40]; char value[200]; } aliases[MAX_ALIASES];

#define MAX_HISTORY 64
#define HIST_LINE 512
static char history[MAX_HISTORY][HIST_LINE];
static int history_count;

fs_node *shell_cwd(void) { return cwd; }
void shell_set_cwd(fs_node *n) { if (n) cwd = n; }
int shell_last_status(void) { return last_status; }

/* ------------------------------------------------------------------ vars */

static int var_find(const char *name) {
    for (int i = 0; i < MAX_VARS; i++)
        if (vars[i].used && !strcmp(vars[i].name, name)) return i;
    return -1;
}

static void var_set(const char *name, const char *value) {
    int i = var_find(name);
    if (i < 0) {
        for (int j = 0; j < MAX_VARS; j++) if (!vars[j].used) { i = j; break; }
        if (i < 0) return;
        vars[i].used = true;
        strncpy(vars[i].name, name, sizeof vars[i].name - 1);
    }
    strncpy(vars[i].value, value ? value : "", sizeof vars[i].value - 1);
    vars[i].value[sizeof vars[i].value - 1] = 0;
}

static const char *var_get(const char *name) {
    static char special[64];
    if (!strcmp(name, "?")) {
        ksnprintf(special, sizeof special, "%d", last_status);
        return special;
    }
    if (!strcmp(name, "PWD")) {
        static char p[256];
        fs_path(cwd, p, sizeof p);
        return p;
    }
    if (!strcmp(name, "0")) return "conch";
    if (!strcmp(name, "$")) return "1";
    int i = var_find(name);
    return i >= 0 ? vars[i].value : NULL;
}

static int alias_find(const char *name) {
    for (int i = 0; i < MAX_ALIASES; i++)
        if (aliases[i].name[0] && !strcmp(aliases[i].name, name)) return i;
    return -1;
}

static void history_add(const char *line) {
    if (!line || !*line) return;
    if (history_count > 0 && !strcmp(history[history_count - 1], line)) return;
    if (history_count == MAX_HISTORY) {
        memmove(history[0], history[1], (size_t)(MAX_HISTORY - 1) * HIST_LINE);
        history_count--;
    }
    strncpy(history[history_count], line, HIST_LINE - 1);
    history[history_count][HIST_LINE - 1] = 0;
    history_count++;
}

static int expand_one(const char **pp, char *dst, size_t cap) {
    const char *p = *pp;
    char name[48];
    size_t n = 0;

    if (*p == '{') {
        p++;
        while (*p && *p != '}' && n < sizeof name - 1) name[n++] = *p++;
        if (*p == '}') p++;
    } else if (*p == '?') {
        name[0] = '?'; name[1] = 0; n = 1; p++;
    } else if (*p == '$') {
        name[0] = '$'; name[1] = 0; n = 1; p++;
    } else {
        while ((isalnum((unsigned char)*p) || *p == '_') && n < sizeof name - 1) name[n++] = *p++;
    }
    name[n] = 0;
    *pp = p;

    const char *val = name[0] ? var_get(name) : NULL;
    if (!val) return 0;
    size_t l = strlen(val);
    if (l > cap - 1) l = cap - 1;
    memcpy(dst, val, l);
    return (int)l;
}

/* -------------------------------------------------------------- tokenizer */

typedef enum {
    TK_WORD, TK_PIPE, TK_GT, TK_GTGT, TK_LT, TK_AND, TK_OR, TK_SEMI, TK_END
} tk_type;

#define TOKEN_MAX 48
#define TOKEN_TEXT 192

typedef struct {
    tk_type type;
    char text[TOKEN_TEXT];
    bool glob;
} token_t;

static bool wildcard(const char *pat, const char *s) {
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (!*pat) return true;
            for (; *s; s++) if (wildcard(pat, s)) return true;
            return wildcard(pat, s);
        }
        if (*pat == '?') {
            if (!*s) return false;
            pat++; s++;
            continue;
        }
        if (*pat != *s) return false;
        pat++; s++;
    }
    return !*s;
}

static int glob_word(const char *word, token_t *out, int max) {
    char dir[200];
    const char *pat = word;
    const char *slash = strrchr(word, '/');

    if (slash) {
        size_t dl = (size_t)(slash - word) + 1;
        if (dl >= sizeof dir) return 0;
        memcpy(dir, word, dl);
        dir[dl] = 0;
        pat = slash + 1;
    } else {
        dir[0] = 0;
    }

    fs_node *d = dir[0] ? fs_resolve(cwd, dir) : cwd;
    if (!d || d->type != FS_DIR) return 0;

    int count = 0;
    for (fs_node *c = d->children; c && count < max; c = c->next) {
        if (wildcard(pat, c->name)) {
            out[count].type = TK_WORD;
            out[count].glob = false;
            ksnprintf(out[count].text, TOKEN_TEXT, "%s%s", dir, c->name);
            count++;
        }
    }
    return count;
}

static int tokenize(const char *line, token_t *t, int max) {
    int n = 0;
    const char *p = line;

    while (*p && n < max - 1) {
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
        if (!*p || *p == '#') break;

        tk_type op = TK_END;
        if (p[0] == '&' && p[1] == '&') { op = TK_AND;  p += 2; }
        else if (p[0] == '|' && p[1] == '|') { op = TK_OR;   p += 2; }
        else if (p[0] == '|') { op = TK_PIPE; p++; }
        else if (p[0] == '>' && p[1] == '>') { op = TK_GTGT; p += 2; }
        else if (p[0] == '>') { op = TK_GT;   p++; }
        else if (p[0] == '<') { op = TK_LT;   p++; }
        else if (p[0] == ';') { op = TK_SEMI; p++; }

        if (op != TK_END) {
            t[n].type = op;
            t[n].text[0] = 0;
            t[n].glob = false;
            n++;
            continue;
        }

        char buf[TOKEN_TEXT];
        size_t len = 0;
        bool glob = false;

        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '|' &&
               *p != '>' && *p != '<' && *p != ';' && !(p[0] == '&' && p[1] == '&')) {
            char c = *p;
            if (c == '\\' && p[1]) {
                p++;
                if (len < TOKEN_TEXT - 1) buf[len++] = *p;
                p++;
                continue;
            }
            if (c == '\'') {
                p++;
                while (*p && *p != '\'') {
                    if (len < TOKEN_TEXT - 1) buf[len++] = *p;
                    p++;
                }
                if (*p == '\'') p++;
                continue;
            }
            if (c == '"') {
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) {
                        p++;
                        if (len < TOKEN_TEXT - 1) buf[len++] = *p;
                        p++;
                    } else if (*p == '$') {
                        p++;
                        char tmp[200];
                        int k = expand_one(&p, tmp, sizeof tmp);
                        for (int i = 0; i < k && len < TOKEN_TEXT - 1; i++) buf[len++] = tmp[i];
                    } else {
                        if (len < TOKEN_TEXT - 1) buf[len++] = *p;
                        p++;
                    }
                }
                if (*p == '"') p++;
                continue;
            }
            if (c == '$') {
                p++;
                char tmp[200];
                int k = expand_one(&p, tmp, sizeof tmp);
                for (int i = 0; i < k && len < TOKEN_TEXT - 1; i++) buf[len++] = tmp[i];
                continue;
            }
            if (c == '*' || c == '?') glob = true;
            if (len < TOKEN_TEXT - 1) buf[len++] = c;
            p++;
        }
        buf[len] = 0;
        t[n].type = TK_WORD;
        t[n].glob = glob;
        strncpy(t[n].text, buf, TOKEN_TEXT - 1);
        t[n].text[TOKEN_TEXT - 1] = 0;
        n++;
    }

    t[n].type = TK_END;
    t[n].text[0] = 0;
    t[n].glob = false;
    return n;
}

static int expand_globs(const token_t *in, int n, token_t *out, int max) {
    int m = 0;
    for (int i = 0; i < n && m < max - 1; i++) {
        if (in[i].type != TK_WORD || !in[i].glob) {
            out[m++] = in[i];
            continue;
        }
        token_t matches[16];
        int k = glob_word(in[i].text, matches, 16);
        if (k <= 0) {
            out[m++] = in[i];
        } else {
            for (int j = 0; j < k && m < max - 1; j++) out[m++] = matches[j];
        }
    }
    out[m].type = TK_END;
    out[m].text[0] = 0;
    out[m].glob = false;
    return m;
}

/* ---------------------------------------------------------------- commands */

typedef int (*builtin_fn)(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err);

typedef struct {
    const char *name;
    builtin_fn fn;
    const char *help;
} builtin_t;

static int b_help(int, char **, stream_t *, stream_t *, stream_t *);
static int b_echo(int, char **, stream_t *, stream_t *, stream_t *);
static int b_pwd(int, char **, stream_t *, stream_t *, stream_t *);
static int b_cd(int, char **, stream_t *, stream_t *, stream_t *);
static int b_ls(int, char **, stream_t *, stream_t *, stream_t *);
static int b_cat(int, char **, stream_t *, stream_t *, stream_t *);
static int b_head(int, char **, stream_t *, stream_t *, stream_t *);
static int b_tail(int, char **, stream_t *, stream_t *, stream_t *);
static int b_wc(int, char **, stream_t *, stream_t *, stream_t *);
static int b_grep(int, char **, stream_t *, stream_t *, stream_t *);
static int b_touch(int, char **, stream_t *, stream_t *, stream_t *);
static int b_mkdir(int, char **, stream_t *, stream_t *, stream_t *);
static int b_rm(int, char **, stream_t *, stream_t *, stream_t *);
static int b_cp(int, char **, stream_t *, stream_t *, stream_t *);
static int b_mv(int, char **, stream_t *, stream_t *, stream_t *);
static int b_tree(int, char **, stream_t *, stream_t *, stream_t *);
static int b_df(int, char **, stream_t *, stream_t *, stream_t *);
static int b_sync(int, char **, stream_t *, stream_t *, stream_t *);
static int b_store(int, char **, stream_t *, stream_t *, stream_t *);
static int b_baseline(int, char **, stream_t *, stream_t *, stream_t *);
static int b_platform(int, char **, stream_t *, stream_t *, stream_t *);
static int b_ip(int, char **, stream_t *, stream_t *, stream_t *);
static int b_ping(int, char **, stream_t *, stream_t *, stream_t *);
static int b_ipv6(int, char **, stream_t *, stream_t *, stream_t *);
static int b_fw(int, char **, stream_t *, stream_t *, stream_t *);
static int b_install(int, char **, stream_t *, stream_t *, stream_t *);
static int b_ping6(int, char **, stream_t *, stream_t *, stream_t *);
static int b_wifi(int, char **, stream_t *, stream_t *, stream_t *);
static int b_kthreads(int, char **, stream_t *, stream_t *, stream_t *);
static int b_http(int, char **, stream_t *, stream_t *, stream_t *);
static int b_netstat(int, char **, stream_t *, stream_t *, stream_t *);
static int b_app(int, char **, stream_t *, stream_t *, stream_t *);
static int b_file(int, char **, stream_t *, stream_t *, stream_t *);
static int b_compat(int, char **, stream_t *, stream_t *, stream_t *);
static int b_run(int, char **, stream_t *, stream_t *, stream_t *);
static int b_which(int, char **, stream_t *, stream_t *, stream_t *);
static int b_ps(int, char **, stream_t *, stream_t *, stream_t *);
static int b_mem(int, char **, stream_t *, stream_t *, stream_t *);
static int b_free(int, char **, stream_t *, stream_t *, stream_t *);
static int b_uname(int, char **, stream_t *, stream_t *, stream_t *);
static int b_uptime(int, char **, stream_t *, stream_t *, stream_t *);
static int b_date(int, char **, stream_t *, stream_t *, stream_t *);
static int b_mount(int, char **, stream_t *, stream_t *, stream_t *);
static int b_env(int, char **, stream_t *, stream_t *, stream_t *);
static int b_set(int, char **, stream_t *, stream_t *, stream_t *);
static int b_unset(int, char **, stream_t *, stream_t *, stream_t *);
static int b_alias(int, char **, stream_t *, stream_t *, stream_t *);
static int b_history(int, char **, stream_t *, stream_t *, stream_t *);
static int b_trace(int, char **, stream_t *, stream_t *, stream_t *);
static int b_syscalls(int, char **, stream_t *, stream_t *, stream_t *);
static int b_bench(int, char **, stream_t *, stream_t *, stream_t *);
static int b_selftest(int, char **, stream_t *, stream_t *, stream_t *);
static int b_softboot(int, char **, stream_t *, stream_t *, stream_t *);
static int b_desktop(int, char **, stream_t *, stream_t *, stream_t *);
static int b_clear(int, char **, stream_t *, stream_t *, stream_t *);
static int b_exit(int, char **, stream_t *, stream_t *, stream_t *);
static int b_reboot(int, char **, stream_t *, stream_t *, stream_t *);
static int b_halt(int, char **, stream_t *, stream_t *, stream_t *);
static int b_bool(int, char **, stream_t *, stream_t *, stream_t *);
static int b_version(int, char **, stream_t *, stream_t *, stream_t *);

static const builtin_t builtins[] = {
    { "help",     b_help,     "list commands or describe one" },
    { "echo",     b_echo,     "write arguments to output (-n)" },
    { "pwd",      b_pwd,      "print the working directory" },
    { "cd",       b_cd,       "change directory" },
    { "ls",       b_ls,       "list directory (-l, -a)" },
    { "cat",      b_cat,      "concatenate files to output" },
    { "head",     b_head,     "first lines (-n N)" },
    { "tail",     b_tail,     "last lines (-n N)" },
    { "wc",       b_wc,       "count lines, words, bytes (-l -w -c)" },
    { "grep",     b_grep,     "search lines for a pattern (-i -n -c)" },
    { "touch",    b_touch,    "create a file (existing files are kept)" },
    { "mkdir",    b_mkdir,    "create directories (-p)" },
    { "rm",       b_rm,       "remove files (-r, -f)" },
    { "cp",       b_cp,       "copy a file" },
    { "mv",       b_mv,       "move or rename a file" },
    { "tree",     b_tree,     "recursive listing" },
    { "df",       b_df,       "filesystem usage" },
    { "sync",     b_sync,     "save the in-memory tree to the disk" },
    { "baseline", b_baseline, "hardware baseline check for this machine" },
    { "platform", b_platform, "firmware, CPU, ACPI, PCI and display details" },
    { "store",    b_store,    "persistent store status" },
    { "ip",       b_ip,       "network status and configuration" },
    { "ping",     b_ping,     "send ICMP echo requests" },
    { "ipv6",     b_ipv6,     "IPv6 status, ICMPv6 and UDP6" },
    { "ping6",    b_ping6,    "send ICMPv6 echo requests" },
    { "fw",       b_fw,       "packet firewall rules (show, add, del, default)" },
    { "install",  b_install,  "write GPT + spiralfs to a disk (install N yes)" },
    { "wifi",     b_wifi,     "scan and associate a wireless network" },
    { "kthreads", b_kthreads, "exercise cooperative kernel threads" },
    { "http",     b_http,     "fetch a URL or serve files" },
    { "netstat",  b_netstat,  "network connections and listeners" },
    { "app",      b_app,      "install, list, run or remove applications" },
    { "file",     b_file,     "identify binary formats" },
    { "compat",   b_compat,   "show the compatibility matrix" },
    { "run",      b_run,      "execute a binary with its native runner" },
    { "which",    b_which,    "locate a command" },
    { "ps",       b_ps,       "list processes" },
    { "mem",      b_mem,      "kernel heap and frame stats" },
    { "free",     b_free,     "free memory" },
    { "uname",    b_uname,    "system information (-a)" },
    { "uptime",   b_uptime,   "time since boot" },
    { "date",     b_date,     "read the CMOS clock" },
    { "mount",    b_mount,    "list mounted filesystems" },
    { "env",      b_env,      "print environment" },
    { "set",      b_set,      "set shell variables (NAME=VALUE)" },
    { "export",   b_set,      "same as set" },
    { "unset",    b_unset,    "remove a variable" },
    { "alias",    b_alias,    "define or list aliases" },
    { "history",  b_history,  "command history" },
    { "trace",    b_trace,    "toggle syscall tracing" },
    { "syscalls", b_syscalls, "list the implemented ABI surface" },
    { "bench",    b_bench,    "microbenchmarks" },
    { "selftest", b_selftest, "run the kernel test suite" },
    { "softboot", b_softboot, "restart one section, or roll all of them" },
    { "desktop",  b_desktop,  "desktop status, windows, taps, timing" },
    { "clear",    b_clear,    "clear the screen" },
    { "version",  b_version,  "version and build stamp" },
    { "exit",     b_exit,     "leave the shell" },
    { "reboot",   b_reboot,   "restart the machine" },
    { "halt",     b_halt,     "stop the machine" },
    { "poweroff", b_halt,     "stop the machine" },
    { "true",     b_bool,     "do nothing successfully" },
    { "false",    b_bool,     "return failure" },
};

static const builtin_t *find_builtin(const char *name) {
    for (size_t i = 0; i < ARRAY_LEN(builtins); i++)
        if (!strcmp(builtins[i].name, name)) return &builtins[i];
    return NULL;
}

/* ---------------------------------------------------------------- firewall */

static bool fw_num(const char *s, const char **end, uint16_t *out) {
    unsigned v = 0;
    if (*s < '0' || *s > '9') return false;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (unsigned)(*s - '0');
        if (v > 0xFFFF) return false;
        s++;
    }
    *out = (uint16_t)v;
    if (end) *end = s;
    return true;
}

static bool fw_port_range(const char *s, uint16_t *lo, uint16_t *hi) {
    if (!strcmp(s, "any")) { *lo = 0; *hi = 0xFFFF; return true; }
    const char *e = NULL;
    if (!fw_num(s, &e, lo)) return false;
    if (*e == '-') {
        if (!fw_num(e + 1, &e, hi)) return false;
    } else {
        *hi = *lo;
    }
    return *e == 0 && *lo <= *hi;
}

static bool fw_proto_num(const char *s, uint8_t *proto) {
    if (!strcmp(s, "any")) { *proto = 0; return true; }
    if (!strcmp(s, "icmp")) { *proto = 1; return true; }
    if (!strcmp(s, "tcp")) { *proto = 6; return true; }
    if (!strcmp(s, "udp")) { *proto = 17; return true; }
    if (!strcmp(s, "icmp6")) { *proto = 58; return true; }
    const char *e = NULL;
    uint16_t v;
    if (!fw_num(s, &e, &v) || *e || v > 255) return false;
    *proto = (uint8_t)v;
    return true;
}

static bool fw_dir_parse(const char *s, fw_dir_t *dir) {
    if (!strcmp(s, "in")) { *dir = FW_DIR_IN; return true; }
    if (!strcmp(s, "out")) { *dir = FW_DIR_OUT; return true; }
    return false;
}

static bool fw_action_parse(const char *s, bool *allow) {
    if (!strcmp(s, "allow")) { *allow = true; return true; }
    if (!strcmp(s, "drop")) { *allow = false; return true; }
    return false;
}

static int b_install(int argc, char **argv, stream_t *in, stream_t *out,
                     stream_t *err) {
    (void)in;
    if (argc < 2) {
        block_summary(out);
        stream_printf(out, "usage: install N yes       - erase disk N and install a bootable system\n");
        stream_printf(out, "       install N dual yes  - keep what is on disk N and add Spiral\n");
        return 0;
    }
    int idx = 0;
    for (const char *p = argv[1]; *p; p++) {
        if (*p < '0' || *p > '9') { stream_printf(err, "install: bad device\n"); return 1; }
        idx = idx * 10 + (*p - '0');
    }
    const block_dev_t *bd = block_at(idx);
    if (!bd) { stream_printf(err, "install: no such disk\n"); return 1; }

    bool dual = argc > 2 && !strcmp(argv[2], "dual");
    int pos = dual ? 3 : 2;
    if (argc <= pos || strcmp(argv[pos], "yes") != 0) {
        if (dual)
            stream_printf(out,
                          "install: dual boot on %s (%llu MiB): existing partitions and the\n"
                          "install: MBR stay, Spiral gets a boot partition and a spiralfs root\n"
                          "install: at the end of the disk, and the boot menu offers both.\n"
                          "install: repeat with 'dual yes' to write it\n",
                          bd->name, (unsigned long long)block_capacity_bytes(idx) >> 20);
        else
            stream_printf(out, "install: this erases %s (%llu MiB); repeat with 'yes'\n",
                          bd->name, (unsigned long long)block_capacity_bytes(idx) >> 20);
        return 0;
    }
    /* Installing over the disk the live system booted from: the tree is in
     * memory, so stop the background snapshot writer before the table goes. */
    if (store_device() == idx) {
        store_detach();
        stream_printf(out, "install: detached the live store from %s\n", bd->name);
    }
    /* Same for the installed root: the mount would otherwise keep writing
     * through a filesystem handle whose partition the installer is about to
     * replace. */
    if (installer_volume_device() == idx) {
        installer_volume_close();
        stream_printf(out, "install: detached the installed volume from %s\n", bd->name);
    }
    int rc = installer_install((block_dev_t *)bd,
                               dual ? INSTALLER_DUAL : INSTALLER_WHOLE,
                               fs_root(), out);
    if (rc < 0) {
        const char *why = rc == -ENOSPC ? "no room for this layout"
                        : rc == -EIO    ? "a disk read or write failed"
                        : rc == -EINVAL ? "the disk's table was not understood"
                        : rc == -ENOMEM ? "out of memory"
                        : "see the message above";
        stream_printf(err, "install: failed (%d): %s\n", rc, why);
        return 1;
    }
    stream_printf(out, "install: done\n");
    return 0;
}

static int b_fw(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    if (argc == 1 || !strcmp(argv[1], "show")) { fw_status(out); return 0; }
    if (!strcmp(argv[1], "flush")) { fw_flush(); return 0; }
    if (!strcmp(argv[1], "del")) {
        uint16_t idx;
        if (argc < 3 || !fw_num(argv[2], NULL, &idx) || !fw_del(idx)) {
            stream_printf(err, "fw del: invalid rule index\n");
            return 1;
        }
        return 0;
    }
    if (!strcmp(argv[1], "default")) {
        fw_dir_t dir; bool allow;
        if (argc < 4 || !fw_dir_parse(argv[2], &dir) ||
            !fw_action_parse(argv[3], &allow)) {
            stream_printf(err, "usage: fw default <in|out> <allow|drop>\n");
            return 1;
        }
        fw_set_default(dir, allow);
        return 0;
    }
    if (!strcmp(argv[1], "icmp")) {
        if (argc < 3) { stream_printf(err, "usage: fw icmp <allow|drop>\n"); return 1; }
        bool allow;
        if (!fw_action_parse(argv[2], &allow)) {
            stream_printf(err, "usage: fw icmp <allow|drop>\n");
            return 1;
        }
        /* ICMP policy is its own switch; the direction defaults are not
         * rewritten by it. */
        fw_set_icmp_block(!allow);
        return 0;
    }
    if (!strcmp(argv[1], "add")) {
        fw_dir_t dir; bool allow; uint8_t proto = 0;
        uint16_t lo = 0, hi = 0xFFFF;
        uint8_t dst[4] = { 0 }, mask[4] = { 0 };
        if (argc < 6 || !fw_dir_parse(argv[2], &dir) ||
            !fw_action_parse(argv[3], &allow) ||
            !fw_proto_num(argv[4], &proto) ||
            !fw_port_range(argv[5], &lo, &hi)) {
            stream_printf(err,
                "usage: fw add <in|out> <allow|drop> <any|tcp|udp|icmp|icmp6> "
                "<port|lo-hi|any> [dst[/mask]]\n");
            return 1;
        }
        if (argc >= 7) {
            char spec[64];
            strncpy(spec, argv[6], sizeof spec - 1);
            spec[sizeof spec - 1] = 0;
            char *slash = strchr(spec, '/');
            if (slash) { *slash = 0; if (!net_parse_ip(slash + 1, mask)) {
                stream_printf(err, "fw: invalid mask '%s'\n", slash + 1); return 1; } }
            if (!net_parse_ip(spec, dst)) {
                stream_printf(err, "fw: invalid address '%s'\n", spec); return 1;
            }
            if (!slash) memset(mask, 0xFF, 4);
        }
        int idx = fw_add(dir, allow, proto, lo, hi, NULL, NULL, dst, mask);
        if (idx < 0) { stream_printf(err, "fw: rule table is full\n"); return 1; }
        stream_printf(out, "fw: rule %d added\n", idx);
        return 0;
    }
    stream_printf(err, "usage: fw [show|flush|del N|default in|out allow|drop|"
                       "icmp allow|drop|add ...]\n");
    return 1;
}

static void out_str(stream_t *s, const char *str) { stream_write(s, str, strlen(str)); }

/* Read a stream to EOF with a growing buffer (up to 8 MiB). */
static char *read_stream_all(stream_t *in, size_t *out_len) {
    size_t cap = 65536, len = 0;
    char *data = kmalloc(cap + 1);
    if (!data) return NULL;
    while (len < cap) {
        ssize_t n = stream_read(in, data + len, cap - len);
        if (n <= 0) break;
        len += (size_t)n;
        if (len == cap) {
            if (cap >= 8u * 1024 * 1024) break;
            char *nd = krealloc(data, cap * 2 + 1);
            if (!nd) break;
            data = nd;
            cap *= 2;
        }
    }
    data[len] = 0;
    *out_len = len;
    return data;
}

static fs_node *which_cmd(const char *name) {
    if (strchr(name, '/')) return fs_resolve(cwd, name);
    char path[256];
    ksnprintf(path, sizeof path, "/bin/%s", name);
    fs_node *n = fs_resolve(fs_root(), path);
    if (n) return n;
    return fs_resolve(cwd, name);
}

/* ---------------------------------------------------------------- shares */

static int rm_recursive(fs_node *dir) {
    fs_node *c = dir->children;
    while (c) {
        fs_node *next = c->next;
        if (c->type == FS_DIR) {
            if (rm_recursive(c) < 0) return -1;
            fs_unlink_at(dir, c->name);
        } else {
            fs_unlink_at(dir, c->name);
        }
        c = next;
    }
    return 0;
}

static uint64_t fs_usage(fs_node *n) {
    uint64_t total = 0;
    for (fs_node *c = n->children; c; c = c->next) {
        total += c->type == FS_DIR ? fs_usage(c) : c->size;
    }
    return total;
}

static void human_size(char *buf, size_t cap, uint64_t bytes) {
    if (bytes < 1024) ksnprintf(buf, cap, "%lu B", bytes);
    else if (bytes < 1024 * 1024) ksnprintf(buf, cap, "%lu.%lu KiB", bytes / 1024, (bytes % 1024) * 10 / 1024);
    else ksnprintf(buf, cap, "%lu.%lu MiB", bytes / (1024 * 1024), (bytes % (1024 * 1024)) * 10 / (1024 * 1024));
}

static const char *entry_color(fs_node *n) {
    if (n->type == FS_DIR) return "\033[1;34m";
    if (n->mode & 0100) return "\033[1;32m";
    return "";
}

/* ---------------------------------------------------------------- builtins */

static int b_help(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)err;
    if (argc > 1) {
        const builtin_t *b = find_builtin(argv[1]);
        if (!b) { stream_printf(err, "help: no such command: %s\n", argv[1]); return 1; }
        stream_printf(out, "%s - %s\n", b->name, b->help);
        return 0;
    }
    stream_printf(out, "\n  \033[1mconch builtins\033[0m\n\n");
    for (size_t i = 0; i < ARRAY_LEN(builtins); i += 2) {
        stream_printf(out, "  \033[32m%-10s\033[0m %-44s", builtins[i].name, builtins[i].help);
        if (i + 1 < ARRAY_LEN(builtins))
            stream_printf(out, "  \033[32m%-10s\033[0m %s", builtins[i + 1].name, builtins[i + 1].help);
        stream_printf(out, "\n");
    }
    stream_printf(out,
        "\n  syntax: \033[1mcmd args | cmd > file >> file < file ; cmd && cmd || cmd\033[0m\n"
        "  quoting: 'literal' \"expanded\" $VAR ${VAR} $?  globbing: * ?  history: up/down\n"
        "  external programs run through their native personality: /bin/hello, /bin/hello.exe,\n"
        "  /bin/hello.macho, /apps/*.apk\n\n");
    return 0;
}

static int b_echo(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)err;
    bool nl = true;
    int i = 1;
    if (i < argc && !strcmp(argv[i], "-n")) { nl = false; i++; }
    for (; i < argc; i++) {
        if (i > 1 && !(i == 2 && !nl)) out_str(out, " ");
        else if (i > 2) out_str(out, " ");
        out_str(out, argv[i]);
    }
    if (nl) out_str(out, "\n");
    return 0;
}

static int b_pwd(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    char path[256];
    fs_path(cwd, path, sizeof path);
    stream_printf(out, "%s\n", path);
    return 0;
}

static int b_cd(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)out;
    const char *target = argc > 1 ? argv[1] : "/";
    fs_node *n = fs_resolve(cwd, target);
    if (!n) { stream_printf(err, "cd: %s: no such directory\n", target); return 1; }
    if (n->type != FS_DIR) { stream_printf(err, "cd: %s: not a directory\n", target); return 1; }
    cwd = n;
    char path[256];
    fs_path(cwd, path, sizeof path);
    var_set("PWD", path);
    return 0;
}

static void print_entry(stream_t *out, fs_node *n, bool long_fmt) {
    if (long_fmt) {
        char mode[11];
        uint32_t m = n->mode;
        mode[0] = n->type == FS_DIR ? 'd' : '-';
        mode[1] = (m & 0400) ? 'r' : '-';
        mode[2] = (m & 0200) ? 'w' : '-';
        mode[3] = (m & 0100) ? 'x' : '-';
        mode[4] = (m & 040)  ? 'r' : '-';
        mode[5] = (m & 020)  ? 'w' : '-';
        mode[6] = (m & 010)  ? 'x' : '-';
        mode[7] = (m & 04)   ? 'r' : '-';
        mode[8] = (m & 02)   ? 'w' : '-';
        mode[9] = (m & 01)   ? 'x' : '-';
        mode[10] = 0;
        stream_printf(out, "%s %7lu %s%s\033[0m\n", mode,
                      (unsigned long)(n->type == FS_DIR ? 0 : n->size),
                      entry_color(n), n->name);
    } else {
        stream_printf(out, "%s%s\033[0m  ", entry_color(n), n->name);
    }
}

static int b_ls(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    bool long_fmt = false, all = false;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (char *p = argv[i] + 1; *p; p++) {
                if (*p == 'l') long_fmt = true;
                else if (*p == 'a') all = true;
                else { stream_printf(err, "ls: bad option -%c\n", *p); return 1; }
            }
        } else break;
    }
    int status = 0;
    int npaths = (i < argc) ? (argc - i) : 1;
    for (int argi = 0; argi < npaths; argi++) {
        const char *path = (i < argc) ? argv[i + argi] : ".";
        fs_node *n = fs_resolve(cwd, path);
        if (!n) { stream_printf(err, "ls: %s: no such file or directory\n", path); status = 1; }
        else if (n->type == FS_FILE) { print_entry(out, n, long_fmt); if (!long_fmt) out_str(out, "\n"); }
        else {
            if (npaths > 1) stream_printf(out, "%s:\n", path);
            for (fs_node *c = n->children; c; c = c->next) {
                if (!all && c->name[0] == '.') continue;
                print_entry(out, c, long_fmt);
            }
            if (!long_fmt) out_str(out, "\n");
        }
    }
    return status;
}

static int b_cat(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    char buf[512];
    if (argc < 2) {
        long n;
        while ((n = stream_read(in, buf, sizeof buf)) > 0) stream_write(out, buf, (size_t)n);
        return 0;
    }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        fs_node *n = fs_resolve(cwd, argv[i]);
        if (!n || n->type != FS_FILE) { stream_printf(err, "cat: %s: cannot read\n", argv[i]); status = 1; continue; }
        size_t off = 0;
        while (off < n->size) {
            ssize_t got = fs_read(n, off, buf, sizeof buf);
            if (got <= 0) break;
            if (stream_write(out, buf, (size_t)got) < 0) { status = 1; break; }
            off += (size_t)got;
        }
    }
    return status;
}

static int head_tail(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err, bool tail) {
    int count = 10;
    int i = 1;
    if (i < argc && (!strcmp(argv[i], "-n") || !strcmp(argv[i], "-"))) {
        if (i + 1 < argc) { count = (int)strtol(argv[i + 1], NULL, 10); i += 2; }
        else i++;
    }
    if (count < 0) count = 0;

    fs_node *f = (i < argc) ? fs_resolve(cwd, argv[i]) : NULL;
    if (i < argc && (!f || f->type != FS_FILE)) {
        stream_printf(err, "%s: %s: cannot read\n", tail ? "tail" : "head", argv[i]);
        return 1;
    }

    char *data = NULL;
    size_t len = 0;
    if (f) {
        len = f->size;
        data = kmalloc(len + 1);
        if (!data) { stream_printf(err, "out of memory\n"); return 1; }
        fs_read(f, 0, data, len);
        data[len] = 0;
    } else {
        data = read_stream_all(in, &len);
        if (!data) return 1;
    }

    int line = 0;
    size_t start = 0;
    if (!tail) {
        for (size_t p = 0; p <= len; p++) {
            if (p == len || data[p] == '\n') {
                if (line >= count) break;
                stream_write(out, data + start, p - start + (p < len ? 1 : 0));
                if (p < len) line++;
                start = p + 1;
            }
        }
    } else {
        if (count == 0 || len == 0) { kfree(data); return 0; }
        /* Count complete lines, plus a final unterminated one. */
        size_t total = 0;
        for (size_t p = 0; p < len; p++) if (data[p] == '\n') total++;
        if (data[len - 1] != '\n') total++;
        size_t skip = total > (size_t)count ? total - (size_t)count : 0;
        size_t pos = 0;
        for (size_t l = 0; l < skip && pos < len; l++) {
            while (pos < len && data[pos] != '\n') pos++;
            if (pos < len) pos++;
        }
        if (pos < len) stream_write(out, data + pos, len - pos);
    }
    kfree(data);
    return 0;
}

static int b_head(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    return head_tail(argc, argv, in, out, err, false);
}
static int b_tail(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    return head_tail(argc, argv, in, out, err, true);
}

static int b_wc(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)err;
    bool do_lines = false, do_words = false, do_bytes = false;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (char *p = argv[i] + 1; *p; p++) {
                if (*p == 'l') do_lines = true;
                else if (*p == 'w') do_words = true;
                else if (*p == 'c') do_bytes = true;
            }
        } else break;
    }
    if (!do_lines && !do_words && !do_bytes) do_lines = do_words = do_bytes = true;

    char *data = NULL;
    size_t len = 0;
    fs_node *f = (i < argc) ? fs_resolve(cwd, argv[i]) : NULL;
    if (i < argc && (!f || f->type != FS_FILE)) { stream_printf(err, "wc: %s: cannot read\n", argv[i]); return 1; }
    if (f) {
        len = f->size;
        data = kmalloc(len + 1);
        if (!data) return 1;
        fs_read(f, 0, data, len);
    } else {
        data = read_stream_all(in, &len);
        if (!data) return 1;
    }
    size_t lines = 0, words = 0;
    bool inword = false;
    for (size_t p = 0; p < len; p++) {
        if (data[p] == '\n') lines++;
        if (isspace((unsigned char)data[p])) inword = false;
        else if (!inword) { inword = true; words++; }
    }
    bool first = true;
    if (do_lines) { stream_printf(out, "%lu", (unsigned long)lines); first = false; }
    if (do_words) { if (!first) out_str(out, " "); stream_printf(out, "%lu", (unsigned long)words); first = false; }
    if (do_bytes) { if (!first) out_str(out, " "); stream_printf(out, "%lu", (unsigned long)len); first = false; }
    if (f) { if (!first) out_str(out, " "); out_str(out, argv[i]); }
    out_str(out, "\n");
    kfree(data);
    return 0;
}

static int grep_buf(const char *data, size_t len, const char *pattern, bool icase,
                    bool show_num, bool count_only, const char *label, stream_t *out) {
    int matches = 0, lineno = 0;
    size_t start = 0;
    bool prefix = label && label[0];

    for (size_t p = 0; p <= len; p++) {
        if (p != len && data[p] != '\n') continue;
        size_t l = p - start;
        const char *line = data + start;
        bool hit;
        if (icase) {
            char pat[128], low[512];
            size_t pl = strlen(pattern);
            if (pl > sizeof pat - 1) pl = sizeof pat - 1;
            for (size_t k = 0; k < pl; k++) pat[k] = (char)tolower((unsigned char)pattern[k]);
            pat[pl] = 0;
            if (l > sizeof low - 1) l = sizeof low - 1;
            for (size_t k = 0; k < l; k++) low[k] = (char)tolower((unsigned char)line[k]);
            low[l] = 0;
            hit = strstr(low, pat) != NULL;
        } else {
            char save = line[l];
            ((char *)line)[l] = 0;
            hit = strstr(line, pattern) != NULL;
            ((char *)line)[l] = save;
        }
        if (hit) {
            matches++;
            if (!count_only) {
                if (prefix) stream_printf(out, "%s:", label);
                if (show_num) stream_printf(out, "%d:", lineno + 1);
                stream_write(out, line, l);
                out_str(out, "\n");
            }
        }
        lineno++;
        start = p + 1;
    }
    if (count_only) {
        if (prefix) stream_printf(out, "%s:", label);
        stream_printf(out, "%d\n", matches);
    }
    return matches;
}

static int b_grep(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    bool ignore_case = false, show_num = false, count_only = false;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (char *p = argv[i] + 1; *p; p++) {
                if (*p == 'i') ignore_case = true;
                else if (*p == 'n') show_num = true;
                else if (*p == 'c') count_only = true;
            }
        } else break;
    }
    if (i >= argc) { stream_printf(err, "usage: grep [-i] [-n] [-c] pattern [file...]\n"); return 2; }
    const char *pattern = argv[i++];
    int total = 0, status = 0;

    if (i >= argc) {
        size_t len = 0;
        char *data = read_stream_all(in, &len);
        if (!data) return 1;
        total = grep_buf(data, len, pattern, ignore_case, show_num, count_only, NULL, out);
        kfree(data);
        return total ? 0 : 1;
    }

    int nfiles = argc - i;
    for (; i < argc; i++) {
        fs_node *f = fs_resolve(cwd, argv[i]);
        if (!f || f->type != FS_FILE) {
            stream_printf(err, "grep: %s: cannot read\n", argv[i]);
            status = 1;
            continue;
        }
        size_t len = f->size;
        char *data = kmalloc(len + 1);
        if (!data) { status = 1; continue; }
        fs_read(f, 0, data, len);
        data[len] = 0;
        total += grep_buf(data, len, pattern, ignore_case, show_num, count_only,
                          nfiles > 1 ? argv[i] : NULL, out);
        kfree(data);
    }
    if (status == 0 && total == 0) status = 1;
    return status;
}

static int b_touch(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)out;
    if (argc < 2) { stream_printf(err, "usage: touch file...\n"); return 2; }
    int status = 0;
    for (int i = 1; i < argc; i++) {
        fs_node *n = NULL;
        int rc = fs_create_at(cwd, argv[i], &n);
        if (rc < 0) { stream_printf(err, "touch: %s: cannot create\n", argv[i]); status = 1; }
    }
    return status;
}

static int b_mkdir(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)out;
    bool parents = false;
    int i = 1;
    if (i < argc && !strcmp(argv[i], "-p")) { parents = true; i++; }
    if (i >= argc) { stream_printf(err, "usage: mkdir [-p] dir...\n"); return 2; }
    int status = 0;
    for (; i < argc; i++) {
        if (!parents) {
            if (fs_resolve(cwd, argv[i])) {
                stream_printf(err, "mkdir: %s: already exists\n", argv[i]);
                status = 1;
                continue;
            }
            char parent[256];
            ksnprintf(parent, sizeof parent, "%s", argv[i]);
            char *slash = strrchr(parent, '/');
            if (slash) {
                *slash = 0;
                const char *pp = parent[0] ? parent : "/";
                fs_node *pd = fs_resolve(cwd, pp);
                if (!pd || pd->type != FS_DIR) {
                    stream_printf(err, "mkdir: %s: no such parent (-p)\n", argv[i]);
                    status = 1;
                    continue;
                }
            }
        }
        if (fs_mkdir_at(cwd, argv[i]) < 0) {
            stream_printf(err, "mkdir: %s: cannot create\n", argv[i]);
            status = 1;
        }
    }
    return status;
}

static int b_rm(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)out;
    bool recursive = false, force = false;
    int i = 1;
    for (; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            for (char *p = argv[i] + 1; *p; p++) {
                if (*p == 'r' || *p == 'R') recursive = true;
                else if (*p == 'f') force = true;
            }
        } else break;
    }
    if (i >= argc) { stream_printf(err, "usage: rm [-r] [-f] path...\n"); return 2; }
    int status = 0;
    for (; i < argc; i++) {
        fs_node *n = fs_resolve(cwd, argv[i]);
        if (!n) {
            if (!force) { stream_printf(err, "rm: %s: no such file\n", argv[i]); status = 1; }
            continue;
        }
        if (n->type == FS_DIR) {
            if (!recursive) { stream_printf(err, "rm: %s: is a directory (-r)\n", argv[i]); status = 1; continue; }
            rm_recursive(n);
        }
        if (fs_unlink_at(cwd, argv[i]) < 0) { stream_printf(err, "rm: %s: failed\n", argv[i]); status = 1; }
    }
    return status;
}

static int b_cp(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)out;
    if (argc < 3) { stream_printf(err, "usage: cp source dest\n"); return 2; }
    fs_node *src = fs_resolve(cwd, argv[1]);
    if (!src || src->type != FS_FILE) { stream_printf(err, "cp: %s: cannot read\n", argv[1]); return 1; }
    fs_node *dst = fs_resolve(cwd, argv[2]);
    if (dst && dst->type == FS_DIR) {
        char path[256];
        ksnprintf(path, sizeof path, "%s/%s", argv[2], src->name);
        dst = NULL;
        int rc = fs_create_at(cwd, path, &dst);
        if (rc < 0) { stream_printf(err, "cp: cannot create %s\n", path); return 1; }
    } else if (!dst) {
        int rc = fs_create_at(cwd, argv[2], &dst);
        if (rc < 0) { stream_printf(err, "cp: cannot create %s\n", argv[2]); return 1; }
    }
    if (dst == src) {
        stream_printf(err, "cp: %s and %s are the same file\n", argv[1], argv[2]);
        return 1;
    }
    fs_truncate(dst);
    if (src->size) fs_write(dst, 0, src->data, src->size);
    return 0;
}

static int b_mv(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    int rc = b_cp(argc, argv, in, out, err);
    if (rc) return rc;
    return fs_unlink_at(cwd, argv[1]) < 0 ? 1 : 0;
}

static void tree_walk(fs_node *dir, stream_t *out, const char *prefix, int depth) {
    if (depth > 6) return;
    for (fs_node *c = dir->children; c; c = c->next) {
        stream_printf(out, "%s%s%s%s\033[0m\n", prefix, entry_color(c), c->name,
                      c->type == FS_DIR ? "/" : "");
        if (c->type == FS_DIR) {
            char next[256];
            ksnprintf(next, sizeof next, "%s  ", prefix);
            tree_walk(c, out, next, depth + 1);
        }
    }
}

static int b_tree(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    const char *path = argc > 1 ? argv[1] : ".";
    fs_node *n = fs_resolve(cwd, path);
    if (!n) { stream_printf(err, "tree: %s: not found\n", path); return 1; }
    bool root_path = !strcmp(path, "/");
    stream_printf(out, "%s%s%s\033[0m\n", entry_color(n), path,
                  n->type == FS_DIR && !root_path ? "/" : "");
    if (n->type == FS_DIR) tree_walk(n, out, "  ", 0);
    return 0;
}

static int b_df(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    char human[32];
    human_size(human, sizeof human, fs_usage(fs_root()));
    stream_printf(out, "Filesystem     Size  Mounted on\n");
    stream_printf(out, "ramfs        %6s  /  (live tree, initrd + disk snapshot)\n", human);
    if (installer_volume_ready()) {
        human_size(human, sizeof human, installer_volume_bytes());
        stream_printf(out, "spiralfs     %6s  /  (installed volume %s, writable)\n",
                      human, installer_volume_path());
        return 0;
    }
    if (store_ready()) {
        const store_info_t *s = store_info();
        human_size(human, sizeof human, s->capacity_bytes);
        stream_printf(out, "ata0         %6s  /  (persistent snapshot, gen %lu)\n",
                      human, (unsigned long)s->generation);
    } else {
        stream_printf(out, "ata0            -  no disk attached: / is volatile\n");
    }
    return 0;
}

static int b_sync(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in;
    if (installer_volume_ready()) {
        if (!installer_sync_volume(true)) {
            stream_printf(err, "sync: writing the installed volume failed\n");
            return 1;
        }
        stream_printf(out, "sync: installed volume %s written (%lu changes)\n",
                      installer_volume_path(), (unsigned long)fs_changes());
        return 0;
    }
    if (!store_ready()) {
        stream_printf(err, "sync: no ATA disk attached; the ramfs is volatile\n");
        return 1;
    }
    bool ok = store_sync(true);
    const store_info_t *s = store_info();
    if (!ok) {
        stream_printf(err, "sync: %s\n", s->last_error[0] ? s->last_error : "write failed");
        return 1;
    }
    stream_printf(out, "sync: %lu bytes, %lu records, generation %lu, %lu ms\n",
                  (unsigned long)s->bytes, (unsigned long)s->records,
                  (unsigned long)s->generation, (unsigned long)s->sync_ms);
    return 0;
}

static int b_baseline(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    baseline_summary(out);
    return baseline_meets() ? 0 : 1;
}

static int b_platform(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    platform_summary(out);
    return 0;
}

static int b_store(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    const store_info_t *s = store_info();
    if (installer_volume_ready()) {
        char human[32];
        human_size(human, sizeof human, installer_volume_bytes());
        stream_printf(out, "store: installed volume /dev/%s  (%s, spiralfs on the boot disk)\n",
                      installer_volume_path(), human);
        stream_printf(out, "  sync       on 'sync', on halt and every 4 s while the tree changes\n");
        stream_printf(out, "  mutated    %lu filesystem operations since boot\n",
                      (unsigned long)fs_changes());
        return 0;
    }
    if (!store_ready()) {
        stream_printf(out, "store: no disk (ramfs only, nothing survives a reboot)\n");
        return 0;
    }
    const block_dev_t *a = block_primary();
    stream_printf(out, "store: /dev/%s  %s (%s)\n", a ? a->name : "none",
                  a ? a->model : "no disk", a ? a->driver : "-");
    stream_printf(out, "  capacity   %lu KiB (%lu sectors)\n",
                  (unsigned long)(s->capacity_bytes / 1024), (unsigned long)s->sectors);
    stream_printf(out, "  snapshot   %lu bytes, %lu records, generation %lu, slot %c\n",
                  (unsigned long)s->bytes, (unsigned long)s->records,
                  (unsigned long)s->generation, s->slot ? 'B' : 'A');
    stream_printf(out, "  free       %lu KiB\n", (unsigned long)(store_free_bytes() / 1024));
    stream_printf(out, "  syncs      %lu writes, last %lu ms (%s)\n",
                  (unsigned long)s->writes, (unsigned long)s->sync_ms,
                  s->last_ok ? "ok" : s->last_error);
    stream_printf(out, "  mutated    %lu filesystem operations since boot\n",
                  (unsigned long)fs_changes());
    return 0;
}

/* --------------------------------------------------------------- network */

static int mask_from_prefix(const char *s, uint8_t out[4]) {
    char *end = NULL;
    long p = strtol(s, &end, 10);
    if (end == s || *end || p < 0 || p > 32) return -1;
    for (int i = 0; i < 4; i++) {
        int bits = (int)p - i * 8;
        out[i] = bits >= 8 ? 255 : bits <= 0 ? 0 : (uint8_t)(0xFFu << (8 - bits));
    }
    return 0;
}

static void print_ip_config(stream_t *out) {
    const net_info_t *n = net_info();
    char ip[20], mask[20], gw[20];
    net_format_ip(ip, sizeof ip, n->ip);
    net_format_ip(mask, sizeof mask, n->mask);
    net_format_ip(gw, sizeof gw, n->gw);
    stream_printf(out, "ip: %s/%s via %s (%s)\n", ip, mask, gw, n->dhcp_state);
}

static int b_ip(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    if (argc < 2 || !strcmp(argv[1], "status")) { net_status(out); return 0; }
    if (!strcmp(argv[1], "dhcp")) {
        stream_printf(out, "dhcp: requesting a lease...\n");
        bool ok = net_dhcp();
        if (!ok) {
            stream_printf(err, "dhcp: no lease (%s)\n", net_info()->dhcp_state);
            return 1;
        }
        print_ip_config(out);
        return 0;
    }
    if (!strcmp(argv[1], "set")) {
        if (argc < 4) {
            stream_printf(err, "usage: ip set ADDRESS[/PREFIX] GATEWAY\n");
            return 2;
        }
        char addr[40];
        strncpy(addr, argv[2], sizeof addr - 1);
        addr[sizeof addr - 1] = 0;
        char *slash = strchr(addr, '/');
        uint8_t ip[4], mask[4] = { 255, 255, 255, 0 }, gw[4];
        if (slash) {
            *slash = 0;
            if (mask_from_prefix(slash + 1, mask) < 0) {
                stream_printf(err, "ip: bad prefix length\n");
                return 2;
            }
        }
        if (!net_parse_ip(addr, ip) || !net_parse_ip(argv[3], gw)) {
            stream_printf(err, "ip: bad address\n");
            return 2;
        }
        if (!net_set_static(ip, mask, gw)) {
            stream_printf(err, "ip: no network adapter\n");
            return 1;
        }
        print_ip_config(out);
        return 0;
    }
    if (!strcmp(argv[1], "dns")) {
        uint8_t dns[4];
        if (argc < 3 || !net_parse_ip(argv[2], dns)) {
            stream_printf(err, "usage: ip dns ADDRESS\n");
            return 2;
        }
        net_set_dns(dns);
        stream_printf(out, "dns: %s\n", argv[2]);
        return 0;
    }
    if (!strcmp(argv[1], "fw")) {
        if (argc < 4) {
            stream_printf(err, "usage: ip fw inbound|outbound|icmp on|off\n");
            return 2;
        }
        bool on = !strcmp(argv[3], "on") || !strcmp(argv[3], "block") ||
                  !strcmp(argv[3], "blocked");
        /* Go through the engine only: the cached net_info flags are a
         * mirror, never the source of truth for policy. */
        if (!strcmp(argv[2], "inbound"))
            net_set_firewall(on, fw_icmp_blocked());
        else if (!strcmp(argv[2], "icmp"))
            fw_set_icmp_block(on);
        else if (!strcmp(argv[2], "outbound") || !strcmp(argv[2], "out"))
            net_set_firewall_out(on);
        else {
            stream_printf(err, "usage: ip fw inbound|outbound|icmp on|off\n");
            return 2;
        }
        stream_printf(out, "firewall: inbound %s, icmp %s, outbound %s\n",
                      fw_default(FW_DIR_IN) ? "open" : "blocked",
                      fw_icmp_blocked() ? "blocked" : "allowed",
                      fw_default(FW_DIR_OUT) ? "open" : "blocked");
        return 0;
    }
    stream_printf(err, "usage: ip [status|dhcp|set ADDR[/N] GW|dns ADDR|fw inbound|outbound|icmp on|off]\n");
    return 2;
}

static int b_ping(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    if (argc < 2) {
        stream_printf(err, "usage: ping HOST [COUNT]\n");
        return 2;
    }
    uint8_t ip[4];
    if (!net_parse_ip(argv[1], ip) && net_resolve(argv[1], ip, 3000) < 0) {
        stream_printf(err, "ping: cannot resolve %s\n", argv[1]);
        return 1;
    }
    int count = argc > 2 ? (int)strtol(argv[2], NULL, 10) : 4;
    int replies = net_ping(ip, count, NULL, out);
    return replies > 0 ? 0 : 1;
}

static int b_ipv6(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    if (argc < 2 || !strcmp(argv[1], "status")) { net6_status(out); return 0; }
    if (!strcmp(argv[1], "ping")) {
        if (argc < 3) { stream_printf(err, "usage: ipv6 ping ADDRESS\n"); return 2; }
        return net6_ping(argv[2], argc > 3 ? (int)strtol(argv[3], NULL, 10) : 3, out) > 0 ? 0 : 1;
    }
    stream_printf(err, "usage: ipv6 [status|ping ADDRESS [COUNT]]\n");
    return 2;
}

static int b_ping6(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    if (argc < 2) { stream_printf(err, "usage: ping6 ADDRESS [COUNT]\n"); return 2; }
    int count = argc > 2 ? (int)strtol(argv[2], NULL, 10) : 4;
    return net6_ping(argv[1], count, out) > 0 ? 0 : 1;
}

static int b_wifi(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    if (!wifi_info()->present) wifi_init();
    const char *sub = argc > 1 ? argv[1] : "status";
    if (!strcmp(sub, "status")) { wifi_status(out); return 0; }
    if (!strcmp(sub, "scan")) {
        wifi_ap_t aps[WIFI_MAX_APS];
        int n = wifi_scan(aps, WIFI_MAX_APS);
        stream_printf(out, "wifi scan: %d network%s\n", n, n == 1 ? "" : "s");
        for (int i = 0; i < n; i++)
            stream_printf(out, "  %-16s %4d dBm  ch %-3u %s\n", aps[i].ssid, aps[i].rssi,
                          aps[i].channel, aps[i].secure ? "PSK" : "open");
        return 0;
    }
    if (!strcmp(sub, "connect")) {
        if (argc < 3) { stream_printf(err, "usage: wifi connect SSID [PSK]\n"); return 2; }
        if (!wifi_connect(argv[2], argc > 3 ? argv[3] : NULL)) {
            stream_printf(err, "wifi: %s\n", wifi_info()->state);
            return 1;
        }
        stream_printf(out, "wifi: associated with %s (%d dBm, channel %u)\n",
                      wifi_info()->ssid, wifi_info()->rssi, wifi_info()->channel);
        return 0;
    }
    if (!strcmp(sub, "disconnect")) { wifi_disconnect(); stream_printf(out, "wifi: disconnected\n"); return 0; }
    stream_printf(err, "usage: wifi [status|scan|connect SSID [PSK]|disconnect]\n");
    return 2;
}

static int b_kthreads(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in;
    bool ok = kthread_selftest();
    stream_printf(ok ? out : err, "kthreads: %s (2 stacks, 12 interleaved runs)\n",
                  ok ? "join ok" : "FAILED");
    return ok ? 0 : 1;
}

static int b_http(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    const char *sub = argc > 1 ? argv[1] : "status";
    if (!strcmp(sub, "get")) {
        if (argc < 3) {
            stream_printf(err, "usage: http get URL\n");
            return 2;
        }
        static char body[8192];
        size_t len = 0;
        int status = 0;
        char ct[48] = { 0 };
        if (http_fetch(argv[2], body, sizeof body, &len, &status, ct, sizeof ct) < 0) {
            stream_printf(err, "http: request failed\n");
            return 1;
        }
        stream_printf(out, "HTTP %d, %lu bytes", status, (unsigned long)len);
        if (ct[0]) stream_printf(out, ", %s", ct);
        stream_printf(out, "\n");
        if (len) {
            stream_write(out, body, len);
            if (body[len - 1] != '\n') stream_write(out, "\n", 1);
        }
        return 0;
    }
    if (!strcmp(sub, "serve")) {
        uint16_t port = argc > 2 ? (uint16_t)strtol(argv[2], NULL, 10) : 8080;
        const char *root = argc > 3 ? argv[3] : "/home/user/www";
        if (http_server_start(port, root) < 0) {
            stream_printf(err, "http: cannot listen (no adapter or port in use)\n");
            return 1;
        }
        uint16_t bound = 0;
        http_server_running(&bound);
        stream_printf(out, "http: serving %s on port %u\n", http_server_root(), bound);
        return 0;
    }
    if (!strcmp(sub, "stop")) {
        http_server_stop();
        stream_printf(out, "http: server stopped\n");
        return 0;
    }
    if (!strcmp(sub, "root")) {
        if (argc < 3) {
            stream_printf(out, "http root: %s\n", http_server_root());
            return 0;
        }
        http_server_set_root(argv[2]);
        stream_printf(out, "http root: %s\n", http_server_root());
        return 0;
    }
    if (!strcmp(sub, "status")) { net_status(out); return 0; }
    stream_printf(err, "usage: http get URL | serve [PORT] [ROOT] | stop | root [DIR]\n");
    return 2;
}

static int b_netstat(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    net_status(out);
    return 0;
}

static int b_app(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    const char *sub = argc > 1 ? argv[1] : "list";
    if (!strcmp(sub, "list") || !strcmp(sub, "status")) {
        apps_status(out);
        return 0;
    }
    if (!strcmp(sub, "install")) {
        if (argc < 3) { stream_printf(err, "usage: app install FILE\n"); return 2; }
        return apps_install(argv[2], out, err);
    }
    if (!strcmp(sub, "import")) {
        fs_node *dir = fs_lookup("/home/user/import");
        if (!dir || dir->type != FS_DIR) {
            stream_printf(err, "app: no host inbox at /home/user/import\n"
                               "  start QEMU with -fw_cfg name=opt/spiral/apps,file=apps.tar\n");
            return 1;
        }
        int total = 0, ok = 0;
        for (fs_node *c = dir->children; c; c = c->next) {
            if (c->type != FS_FILE) continue;
            total++;
            char path[160];
            ksnprintf(path, sizeof path, "/home/user/import/%s", c->name);
            if (apps_install(path, out, err) == 0) ok++;
        }
        if (!total) {
            stream_printf(err, "app: the host inbox is empty\n");
            return 1;
        }
        stream_printf(out, "import: %d of %d file%s installed\n", ok, total,
                      total == 1 ? "" : "s");
        return ok == total ? 0 : 1;
    }
    if (!strcmp(sub, "remove") || !strcmp(sub, "uninstall") || !strcmp(sub, "rm")) {
        if (argc < 3) { stream_printf(err, "usage: app remove NAME\n"); return 2; }
        return apps_remove(argv[2], out, err);
    }
    if (!strcmp(sub, "run")) {
        if (argc < 3) { stream_printf(err, "usage: app run NAME [args...]\n"); return 2; }
        return apps_run(argv[2], argc - 3, argv + 3, in, out, err);
    }
    if (!strcmp(sub, "info")) {
        if (argc < 3) { stream_printf(err, "usage: app info NAME\n"); return 2; }
        const app_entry_t *e = apps_find(argv[2]);
        if (!e) { stream_printf(err, "app: %s: not installed\n", argv[2]); return 1; }
        stream_printf(out, "%s (%s)\n  exec     %s\n  platform %s\n  runner   %s\n",
                      e->name, e->slug, e->exec, e->platform,
                      e->runnable ? e->runner : "none (inspect only)");
        if (e->note[0]) stream_printf(out, "  note     %s\n", e->note);
        return 0;
    }
    stream_printf(err, "app: unknown subcommand '%s' (list, install, run, remove, info)\n", sub);
    return 2;
}

static int b_file(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    if (argc < 2) { stream_printf(err, "usage: file path...\n"); return 2; }
    for (int i = 1; i < argc; i++) {
        fs_node *n = fs_resolve(cwd, argv[i]);
        if (!n) { stream_printf(err, "file: %s: no such file\n", argv[i]); continue; }
        if (n->type == FS_DIR) { stream_printf(out, "%s: directory\n", argv[i]); continue; }
        ident_t id;
        identify_file(n, &id);
        stream_printf(out, "\033[1m%s\033[0m: %s  (%s)\n", argv[i], id.name, id.platform);
        stream_printf(out, "        %s\n", id.detail);
        stream_printf(out, "        runner: \033[36m%s\033[0m%s\n", id.runner,
                      id.runnable ? "" : "  (\033[33mnot executable here\033[0m)");
    }
    return 0;
}

static int b_compat(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    compat_matrix(out);
    return 0;
}

static int b_run(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    if (argc < 2) { stream_printf(err, "usage: run path [args...]\n"); return 2; }
    fs_node *f = which_cmd(argv[1]);
    if (!f) { stream_printf(err, "run: %s: no such file\n", argv[1]); return 127; }
    if (f->type != FS_FILE) { stream_printf(err, "run: %s: is a directory\n", argv[1]); return 126; }
    char cmdline[256];
    size_t used = 0;
    for (int i = 1; i < argc && used < sizeof cmdline - 1; i++)
        used += (size_t)ksnprintf(cmdline + used, sizeof cmdline - used, "%s%s",
                                  i > 1 ? " " : "", argv[i]);
    int rc = proc_run(f, argc - 1, argv + 1, cwd, in, out, err, cmdline);
    return rc < 0 ? 1 : rc;
}

static int b_which(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    if (argc < 2) { stream_printf(err, "usage: which command\n"); return 2; }
    if (find_builtin(argv[1])) { stream_printf(out, "%s: shell builtin\n", argv[1]); return 0; }
    fs_node *n = which_cmd(argv[1]);
    if (!n) { stream_printf(err, "which: %s: not found\n", argv[1]); return 1; }
    char path[256];
    fs_path(n, path, sizeof path);
    stream_printf(out, "%s\n", path);
    return 0;
}

static int b_ps(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    static proc_info_t rows[MAX_PROCS];
    const char *names[] = { "free", "ready", "running", "exited" };
    int n = proc_list(rows, MAX_PROCS);
    stream_printf(out, "  PID  PERSONA   NAME                 STATE\n");
    stream_printf(out, "    1  native    conch                running (ring 0)\n");
    for (int i = 0; i < n; i++) {
        const char *state = (unsigned)rows[i].state < 4 ? names[rows[i].state] : "unknown";
        stream_printf(out, "%5d  %-9s %-20s %s%s\n", rows[i].pid,
                      persona_name(rows[i].persona), rows[i].name, state,
                      rows[i].current ? " (on cpu)" : "");
    }
    return 0;
}

static int b_mem(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    uint64_t used, peak, freeb, pused, ptotal;
    heap_stats(&used, &peak, &freeb);
    page_stats(&pused, &ptotal);
    stream_printf(out, "  kernel heap : %lu KiB used, %lu KiB peak, %lu KiB free\n",
                  used / 1024, peak / 1024, freeb / 1024);
    stream_printf(out, "  user frames : %lu of %lu in use, %lu KiB free\n",
                  pused, ptotal, (ptotal - pused) * 4);
    stream_printf(out, "  heap check  : %s\n", heap_selfcheck() ? "\033[31mFAILED\033[0m" : "ok");
    return 0;
}

static int b_free(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    return b_mem(argc, argv, in, out, err);
}

static int b_uname(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)err;
    bool all = argc > 1 && !strcmp(argv[1], "-a");
    if (all) stream_printf(out, "Spiral spiral " SPIRAL_VERSION " x86_64 multiboot1/long-mode conch\n");
    else stream_printf(out, "Spiral\n");
    return 0;
}

static int b_uptime(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    uint64_t ms = arch_ticks_ms();
    uint64_t s = ms / 1000;
    stream_printf(out, "up %lu:%02lu:%02lu (%lu ms)\n",
                  s / 3600, (s / 60) % 60, s % 60, ms);
    return 0;
}

static uint8_t cmos_read(uint8_t reg) {
    outb(0x70, reg);
    return inb(0x71);
}

static int bcd_to_int(uint8_t v) { return (v & 0x0F) + ((v >> 4) * 10); }

static int b_date(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    while (cmos_read(0x0A) & 0x80) cpu_relax();
    uint8_t sec = cmos_read(0x00), min = cmos_read(0x02), hour = cmos_read(0x04);
    uint8_t day = cmos_read(0x07), mon = cmos_read(0x08), year = cmos_read(0x09);
    uint8_t status = cmos_read(0x0B);

    if (!(status & 0x04)) {
        sec = (uint8_t)bcd_to_int(sec);
        min = (uint8_t)bcd_to_int(min);
        hour = (uint8_t)bcd_to_int(hour & 0x7F);
        day = (uint8_t)bcd_to_int(day);
        mon = (uint8_t)bcd_to_int(mon);
        year = (uint8_t)bcd_to_int(year);
    }
    bool pm = (hour & 0x80) && !(status & 0x02);
    hour &= 0x7F;
    if (pm) hour = (uint8_t)((hour % 12) + 12);

    stream_printf(out, "%04d-%02d-%02d %02d:%02d:%02d UTC\n",
                  2000 + year, mon, day, hour, min, sec);
    return 0;
}

static int b_mount(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    stream_printf(out, "ramfs on / type ramfs (live tree; initrd is the boot seed)\n");
    if (installer_volume_ready())
        stream_printf(out, "spiralfs on / type spiralfs (%s, installed volume, read-write)\n",
                      installer_volume_path());
    else if (store_ready())
        stream_printf(out, "ata0 on / type spiral-store (two-slot snapshot, crc32)\n");
    else
        stream_printf(out, "ata0 not mounted (no ATA disk)\n");
    return 0;
}

static int b_env(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    for (int i = 0; i < MAX_VARS; i++)
        if (vars[i].used) stream_printf(out, "%s=%s\n", vars[i].name, vars[i].value);
    return 0;
}

static int b_set(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    if (argc < 2) return b_env(argc, argv, in, out, err);
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq) { stream_printf(err, "set: expected NAME=VALUE\n"); return 2; }
        char name[40];
        size_t n = (size_t)(eq - argv[i]);
        if (n >= sizeof name) n = sizeof name - 1;
        memcpy(name, argv[i], n);
        name[n] = 0;
        var_set(name, eq + 1);
    }
    return 0;
}

static int b_unset(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)out;
    if (argc < 2) { stream_printf(err, "usage: unset NAME...\n"); return 2; }
    for (int i = 1; i < argc; i++) {
        int idx = var_find(argv[i]);
        if (idx >= 0) vars[idx].used = false;
    }
    return 0;
}

static int b_alias(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in;
    if (argc < 2) {
        for (int i = 0; i < MAX_ALIASES; i++)
            if (aliases[i].name[0]) stream_printf(out, "alias %s='%s'\n", aliases[i].name, aliases[i].value);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq) { stream_printf(err, "alias: expected name=value\n"); return 2; }
        char name[40];
        size_t n = (size_t)(eq - argv[i]);
        if (n >= sizeof name) n = sizeof name - 1;
        memcpy(name, argv[i], n);
        name[n] = 0;
        int slot = alias_find(name);
        if (slot < 0) {
            for (int j = 0; j < MAX_ALIASES; j++) if (!aliases[j].name[0]) { slot = j; break; }
        }
        if (slot < 0) { stream_printf(err, "alias: table full\n"); return 1; }
        strncpy(aliases[slot].name, name, sizeof aliases[slot].name - 1);
        strncpy(aliases[slot].value, eq + 1, sizeof aliases[slot].value - 1);
        aliases[slot].value[sizeof aliases[slot].value - 1] = 0;
    }
    return 0;
}

static int b_history(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    for (int i = 0; i < history_count; i++) stream_printf(out, "%4d  %s\n", i + 1, history[i]);
    return 0;
}

static int b_trace(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)err;
    if (argc > 1) syscall_set_trace(!strcmp(argv[1], "on"));
    stream_printf(out, "syscall tracing is %s\n", syscall_get_trace() ? "on" : "off");
    return 0;
}

static int b_syscalls(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    stream_printf(out,
        "\n  \033[1mLinux x86_64 ABI (persona: linux)\033[0m\n"
        "    read write open openat close lseek fstat newfstatat mmap mprotect munmap brk fork\n"
        "    ioctl writev access nanosleep sched_yield getpid getppid gettid exit exit_group\n"
        "    uname getcwd chdir getuid geteuid getgid getegid arch_prctl set_tid_address\n"
        "    clock_gettime getrandom futex rseq prlimit64 rt_sigaction rt_sigprocmask\n\n"
        "  \033[1mDarwin BSD ABI (persona: darwin)\033[0m\n"
        "    exit read write close chdir getpid getuid geteuid getgid getegid access\n\n"
        "  \033[1mWindows Win32 (persona: windows)\033[0m\n"
        "    GetStdHandle WriteFile WriteConsoleA ExitProcess GetCommandLineA Sleep\n"
        "    GetTickCount64 GetLastError SetLastError VirtualAlloc GetModuleHandleA\n\n"
        "  Unimplemented syscalls return -ENOSYS and are logged once.\n\n");
    return 0;
}

static int b_bench(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    const int N = 20000;
    uint64_t t0 = cpu_rdtsc();
    for (int i = 0; i < N; i++) { void *p = kmalloc(64); kfree(p); }
    uint64_t t1 = cpu_rdtsc();

    fs_node *hello = fs_resolve(fs_root(), "/bin/hello");
    uint64_t t2 = 0, t3 = 0;
    int rc = -1;
    if (hello) {
        t2 = cpu_rdtsc();
        rc = proc_run(hello, 1, (char *[]){ "hello" }, fs_root(), stream_null(), stream_null(), stream_null(), "hello");
        t3 = cpu_rdtsc();
    }

    stream_printf(out, "  kmalloc+kfree pair : %lu cycles\n", (unsigned long)((t1 - t0) / N));
    if (hello) stream_printf(out, "  exec /bin/hello    : %lu cycles (exit %d)\n",
                             (unsigned long)(t3 - t2), rc);
    stream_printf(out, "  ticks since boot   : %lu ms\n", (unsigned long)arch_ticks_ms());
    return 0;
}

static int b_selftest(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    return selftest_run(true);
}

static int b_softboot(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)err;
    const char *sub = argc > 1 ? argv[1] : "list";

    if (!strcmp(sub, "list") || !strcmp(sub, "status")) {
        stream_printf(out, "\n  \033[1mrestartable sections\033[0m\n\n");
        for (int i = 0; i < subsys_count(); i++) {
            const subsys_t *s = subsys_at(i);
            stream_printf(out, "  \033[32m%-9s\033[0m %-8s %2lu restarts  %6lu us  %s\n",
                          s->id, subsys_state_name(subsys_state_at(i)),
                          (unsigned long)subsys_restarts(i),
                          (unsigned long)subsys_last_us(i), s->title);
        }
        stream_printf(out, "\n  softboot <section>   restart just that one\n"
                           "  softboot rolling     all of them, one at a time\n"
                           "  softboot selftest    restart each and verify the system\n\n");
        return 0;
    }
    if (!strcmp(sub, "rolling") || !strcmp(sub, "all")) {
        return subsys_rolling_restart(out) ? 1 : 0;
    }
    if (!strcmp(sub, "selftest")) {
        int checks = 0;
        int fails = subsys_selftest(out, &checks);
        stream_printf(out, "softboot: %d/%d sections usable after a restart\n",
                      checks - fails, checks);
        return fails ? 1 : 0;
    }
    return subsys_restart_by_name(sub, out) ? 0 : 1;
}

static int b_desktop(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)in; (void)err;
    return desktop_command(argc, argv, out);
}

static int b_clear(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)out; (void)err;
    if (desktop_active()) desktop_clear();   /* the window terminal, not VGA */
    else console_clear();
    return 0;
}

static int b_exit(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)out; (void)err;
    exit_requested = true;
    return 0;
}

static int b_reboot(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)out; (void)err;
    arch_reboot();
    return 0;
}

static int b_halt(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    /* Through the stream so the window terminal and the serial console both
     * see it; the boot gate greps for this exact line. */
    stream_printf(out, "\nSystem halted.\n");
    arch_poweroff();
}

static int b_bool(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)out; (void)err;
    return !strcmp(argv[0], "false");
}

static int b_version(int argc, char **argv, stream_t *in, stream_t *out, stream_t *err) {
    (void)argc; (void)argv; (void)in; (void)err;
    stream_printf(out, SPIRAL_NAME " %s (%s) built %s %s\n", SPIRAL_VERSION, SPIRAL_ARCH, __DATE__, __TIME__);
    stream_printf(out, "conch shell, multiboot1 stage-1, 64-bit kernel, personality layer\n");
    return 0;
}

/* ------------------------------------------------------------- execution */

static int call_builtin(const builtin_t *b, int argc, char **argv,
                        stream_t *in, stream_t *out, stream_t *err) {
    return b->fn(argc, argv, in, out, err);
}

static int run_external(fs_node *file, int argc, char **argv, stream_t *in,
                        stream_t *out, stream_t *err, const char *cmdline) {
    int rc = proc_run(file, argc, argv, cwd, in, out, err, cmdline);
    return rc < 0 ? 1 : rc;
}

static int exec_simple(int argc, char **argv, stream_t *in, stream_t *out,
                       stream_t *err, int depth) {
    if (argc == 0) return 0;

    int ai = alias_find(argv[0]);
    if (ai >= 0 && depth < 8) {
        char line[1024];
        size_t used = 0;
        used += (size_t)ksnprintf(line + used, sizeof line - used, "%s", aliases[ai].value);
        for (int i = 1; i < argc && used < sizeof line - 1; i++)
            used += (size_t)ksnprintf(line + used, sizeof line - used, " %s", argv[i]);
        extern int shell_exec_line_depth(const char *, stream_t *, stream_t *, stream_t *, int);
        return shell_exec_line_depth(line, in, out, err, depth + 1);
    }

    const builtin_t *b = find_builtin(argv[0]);
    if (b) return call_builtin(b, argc, argv, in, out, err);

    fs_node *file = which_cmd(argv[0]);
    if (!file) {
        stream_printf(err, "conch: %s: command not found\n", argv[0]);
        return 127;
    }
    if (file->type != FS_FILE) {
        stream_printf(err, "conch: %s: is a directory\n", argv[0]);
        return 126;
    }

    char cmdline[256];
    size_t used = 0;
    for (int i = 0; i < argc && used < sizeof cmdline - 1; i++)
        used += (size_t)ksnprintf(cmdline + used, sizeof cmdline - used, "%s%s",
                                  i ? " " : "", argv[i]);
    return run_external(file, argc, argv, in, out, err, cmdline);
}

typedef struct {
    char *argv[48];
    int argc;
    const char *in_path;
    const char *out_path;
    bool append;
} simple_cmd_t;

static int parse_simple(const token_t *t, int n, simple_cmd_t *c) {
    memset(c, 0, sizeof *c);
    for (int i = 0; i < n; i++) {
        if (t[i].type == TK_WORD) {
            if (c->argc < 48) c->argv[c->argc++] = (char *)t[i].text;
        } else if (t[i].type == TK_GT || t[i].type == TK_GTGT) {
            tk_type op = t[i].type;
            if (i + 1 >= n || t[i + 1].type != TK_WORD) return -EINVAL;
            c->out_path = t[++i].text;
            c->append = (op == TK_GTGT);
        } else if (t[i].type == TK_LT) {
            if (i + 1 >= n || t[i + 1].type != TK_WORD) return -EINVAL;
            c->in_path = t[++i].text;
        }
    }
    return 0;
}

static int run_pipeline(const token_t *t, int n, stream_t *in, stream_t *out, stream_t *err) {
    if (n <= 0) return 0;

    int starts[8], ends[8], nstage = 0, s = 0;
    for (int i = 0; i <= n && nstage < 8; i++) {
        if (i == n || t[i].type == TK_PIPE) {
            if (i > s) { starts[nstage] = s; ends[nstage] = i; nstage++; }
            s = i + 1;
        }
    }
    if (!nstage) return 0;

    pipe_t *pipes[8] = {0};
    stream_t pipe_stream[8];
    for (int i = 0; i < nstage - 1; i++) {
        pipes[i] = pipe_new(65536);
        if (!pipes[i]) { stream_printf(err, "conch: out of memory for pipe\n"); return 1; }
        memset(&pipe_stream[i], 0, sizeof pipe_stream[i]);
        pipe_stream[i].kind = STREAM_PIPE;
        pipe_stream[i].pipe = pipes[i];
    }

    int status = 0;
    for (int stage = 0; stage < nstage; stage++) {
        simple_cmd_t cmd;
        if (parse_simple(t + starts[stage], ends[stage] - starts[stage], &cmd) < 0) {
            stream_printf(err, "conch: syntax error in redirection\n");
            status = 2;
            continue;
        }
        stream_t *si = (stage == 0) ? in : &pipe_stream[stage - 1];
        stream_t *so = (stage == nstage - 1) ? out : &pipe_stream[stage];

        stream_t *owned_in = NULL, *owned_out = NULL;
        if (cmd.in_path) {
            fs_node *f = fs_resolve(cwd, cmd.in_path);
            if (!f || f->type != FS_FILE) {
                stream_printf(err, "conch: %s: cannot open for reading\n", cmd.in_path);
                status = 1;
                goto next_stage;
            }
            owned_in = stream_for_file(f);
            if (owned_in) si = owned_in;
        }
        if (cmd.out_path) {
            fs_node *f = NULL;
            int rc = fs_create_at(cwd, cmd.out_path, &f);
            if (rc < 0) {
                stream_printf(err, "conch: %s: cannot open for writing\n", cmd.out_path);
                status = 1;
                goto next_stage;
            }
            if (!cmd.append) fs_truncate(f);
            owned_out = stream_for_file(f);
            if (owned_out) so = owned_out;
        }

        status = exec_simple(cmd.argc, cmd.argv, si, so, err, 0);

next_stage:
        if (owned_in) kfree(owned_in);
        if (owned_out) kfree(owned_out);
    }

    for (int i = 0; i < nstage - 1; i++) pipe_free(pipes[i]);
    return status;
}

/* Split a raw line on unquoted ; && || so that each segment is expanded and
 * executed in order -- that is what makes $? correct inside a list. */
typedef struct {
    const char *p;
    size_t len;
    tk_type sep;          /* separator that preceded this segment */
} list_seg_t;

static int split_list(const char *line, list_seg_t *segs, int max) {
    int n = 0;
    const char *start = line, *p = line;
    char quote = 0;
    tk_type pending = TK_SEMI;

    while (*p && n < max) {
        char c = *p;
        if (quote) {
            if (c == '\\' && quote == '"' && p[1]) { p += 2; continue; }
            if (c == quote) quote = 0;
            p++;
            continue;
        }
        if (c == '\\' && p[1]) { p += 2; continue; }
        if (c == '\'' || c == '"') { quote = c; p++; continue; }
        if (c == '#' && (p == start || p[-1] == ' ' || p[-1] == '\t')) break;
        if (c == ';' || (c == '&' && p[1] == '&') || (c == '|' && p[1] == '|')) {
            segs[n].p = start;
            segs[n].len = (size_t)(p - start);
            segs[n].sep = pending;
            n++;
            pending = (c == ';') ? TK_SEMI : (c == '&') ? TK_AND : TK_OR;
            p += (c == ';') ? 1 : 2;
            start = p;
            continue;
        }
        p++;
    }
    if (n < max) {
        segs[n].p = start;
        segs[n].len = (size_t)(p - start);
        segs[n].sep = pending;
        n++;
    }
    return n;
}

int shell_exec_line_depth(const char *line, stream_t *in, stream_t *out,
                          stream_t *err, int depth) {
    list_seg_t segs[32];
    int ns = split_list(line, segs, 32);
    int status = 0;
    bool run_next = true;

    for (int s = 0; s < ns; s++) {
        if (s > 0) {
            if (segs[s].sep == TK_AND) run_next = (status == 0);
            else if (segs[s].sep == TK_OR) run_next = (status != 0);
            else run_next = true;
        }
        if (!run_next) continue;

        char buf[1024];
        size_t l = segs[s].len < sizeof buf - 1 ? segs[s].len : sizeof buf - 1;
        memcpy(buf, segs[s].p, l);
        buf[l] = 0;

        token_t raw[TOKEN_MAX];
        token_t toks[TOKEN_MAX * 2];
        int n = tokenize(buf, raw, TOKEN_MAX);
        n = expand_globs(raw, n, toks, TOKEN_MAX * 2);
        if (n == 0) continue;

        status = run_pipeline(toks, n, in, out, err);
        last_status = status;
    }
    return status;
}

int shell_exec_line(const char *line, stream_t *in, stream_t *out, stream_t *err) {
    return shell_exec_line_depth(line, in, out, err, 0);
}

/* ------------------------------------------------------------------- tty */

static void make_prompt(char *buf, size_t cap) {
    char path[256];
    fs_path(cwd, path, sizeof path);
    ksnprintf(buf, cap, "\033[1;32mconch\033[0m:\033[1;34m%s\033[0m%s ",
              path, last_status ? "\033[1;31m!\033[0m" : "");
}

static void redraw(const char *prompt, const char *buf, int len, int cursor) {
    console_puts("\r");
    console_puts(prompt);
    console_write(buf, (size_t)len);
    console_puts("\033[K");
    if (cursor < len) kprintf("\033[%dD", len - cursor);
}

static void complete(char *buf, int *lenp, int *cursorp) {
    int len = *lenp, cursor = *cursorp;
    int start = cursor;
    while (start > 0 && buf[start - 1] != ' ') start--;
    int wordlen = cursor - start;
    char word[200];
    if (wordlen >= (int)sizeof word) return;
    memcpy(word, buf + start, (size_t)wordlen);
    word[wordlen] = 0;

    char candidates[16][TOKEN_TEXT];
    int count = 0;

    if (start == 0) {
        for (size_t i = 0; i < ARRAY_LEN(builtins) && count < 16; i++)
            if (!strncmp(builtins[i].name, word, (size_t)wordlen)) {
                strncpy(candidates[count], builtins[i].name, TOKEN_TEXT - 1);
                candidates[count][TOKEN_TEXT - 1] = 0;
                count++;
            }
        fs_node *bin = fs_resolve(fs_root(), "/bin");
        for (fs_node *c = bin ? bin->children : NULL; c && count < 16; c = c->next)
            if (!strncmp(c->name, word, (size_t)wordlen)) {
                strncpy(candidates[count], c->name, TOKEN_TEXT - 1);
                candidates[count][TOKEN_TEXT - 1] = 0;
                count++;
            }
    } else {
        char dir[200];
        const char *base = word;
        const char *slash = strrchr(word, '/');
        if (slash) {
            size_t dl = (size_t)(slash - word) + 1;
            memcpy(dir, word, dl);
            dir[dl] = 0;
            base = slash + 1;
        } else dir[0] = 0;
        fs_node *d = dir[0] ? fs_resolve(cwd, dir) : cwd;
        size_t bl = strlen(base);
        for (fs_node *c = d ? d->children : NULL; c && count < 16; c = c->next)
            if (!strncmp(c->name, base, bl)) {
                ksnprintf(candidates[count], TOKEN_TEXT, "%s%s", dir, c->name);
                count++;
            }
    }

    if (count == 0) return;

    size_t common = strlen(candidates[0]);
    for (int i = 1; i < count; i++) {
        size_t k = 0;
        while (k < common && candidates[i][k] == candidates[0][k]) k++;
        common = k;
    }
    size_t prefix = (size_t)wordlen;
    if (common > prefix) {
        int add = (int)(common - prefix);
        if (len + add >= 900) return;
        memmove(buf + cursor + add, buf + cursor, (size_t)(len - cursor) + 1);
        memcpy(buf + start + (int)prefix, candidates[0] + prefix, (size_t)add);
        *lenp = len + add;
        *cursorp = cursor + add;
        buf[*lenp] = 0;
    } else if (count == 1) {
        int add = (int)strlen(candidates[0]) - (int)prefix;
        if (add > 0 && len + add + 1 < 900) {
            memmove(buf + cursor + add + 1, buf + cursor, (size_t)(len - cursor) + 1);
            memcpy(buf + start + (int)prefix, candidates[0] + prefix, (size_t)add);
            buf[start + (int)prefix + add] = ' ';
            *lenp = len + add + 1;
            *cursorp = cursor + add + 1;
        }
    } else {
        console_puts("\n");
        for (int i = 0; i < count; i++) kprintf("  %s\n", candidates[i]);
    }
}

static int readline(const char *prompt, char *buf, size_t cap) {
    int len = 0, cursor = 0;
    int hist = history_count;
    char saved[512];
    saved[0] = 0;
    buf[0] = 0;

    redraw(prompt, buf, len, cursor);

    for (;;) {
        in_event ev = input_get();
        switch (ev.type) {
        case IN_ENTER:
            console_puts("\n");
            buf[len] = 0;
            if (len) history_add(buf);
            return len;

        case IN_CHAR:
            if (len + 1 >= (int)cap) break;
            if (cursor == len) {
                buf[len++] = ev.ch;
                cursor = len;
                buf[len] = 0;
                console_putc(ev.ch);
            } else {
                memmove(buf + cursor + 1, buf + cursor, (size_t)(len - cursor) + 1);
                buf[cursor] = ev.ch;
                len++;
                cursor++;
                redraw(prompt, buf, len, cursor);
            }
            break;

        case IN_BACKSPACE:
            if (cursor > 0) {
                memmove(buf + cursor - 1, buf + cursor, (size_t)(len - cursor) + 1);
                cursor--;
                len--;
                redraw(prompt, buf, len, cursor);
            }
            break;

        case IN_DELETE:
            if (cursor < len) {
                memmove(buf + cursor, buf + cursor + 1, (size_t)(len - cursor));
                len--;
                redraw(prompt, buf, len, cursor);
            }
            break;

        case IN_LEFT:  if (cursor > 0) { cursor--; redraw(prompt, buf, len, cursor); } break;
        case IN_RIGHT: if (cursor < len) { cursor++; redraw(prompt, buf, len, cursor); } break;
        case IN_HOME:  cursor = 0; redraw(prompt, buf, len, cursor); break;
        case IN_END:   cursor = len; redraw(prompt, buf, len, cursor); break;

        case IN_UP:
            if (hist > 0) {
                if (hist == history_count) strncpy(saved, buf, sizeof saved - 1);
                hist--;
                strncpy(buf, history[hist], cap - 1);
                buf[cap - 1] = 0;
                len = cursor = (int)strlen(buf);
                redraw(prompt, buf, len, cursor);
            }
            break;

        case IN_DOWN:
            if (hist < history_count) {
                hist++;
                if (hist == history_count) strncpy(buf, saved, cap - 1);
                else strncpy(buf, history[hist], cap - 1);
                buf[cap - 1] = 0;
                len = cursor = (int)strlen(buf);
                redraw(prompt, buf, len, cursor);
            }
            break;

        case IN_TAB:
            complete(buf, &len, &cursor);
            redraw(prompt, buf, len, cursor);
            break;

        case IN_CTRL_C:
            console_puts("^C\n");
            buf[0] = 0;
            input_clear_ctrl_c();
            return -1;

        case IN_CTRL_D:
            if (len == 0) { console_puts("\n"); return -2; }
            if (cursor < len) {
                memmove(buf + cursor, buf + cursor + 1, (size_t)(len - cursor));
                len--;
                redraw(prompt, buf, len, cursor);
            }
            break;

        case IN_CTRL_A: cursor = 0; redraw(prompt, buf, len, cursor); break;
        case IN_CTRL_E: cursor = len; redraw(prompt, buf, len, cursor); break;
        case IN_CTRL_U:
            buf[cursor] = 0;
            len = cursor;
            redraw(prompt, buf, len, cursor);
            break;
        case IN_CTRL_K:
            buf[cursor] = 0;
            len = cursor;
            redraw(prompt, buf, len, cursor);
            break;
        case IN_CTRL_W: {
            int end = cursor;
            while (cursor > 0 && buf[cursor - 1] == ' ') cursor--;
            while (cursor > 0 && buf[cursor - 1] != ' ') cursor--;
            memmove(buf + cursor, buf + end, (size_t)(len - end) + 1);
            len -= end - cursor;
            redraw(prompt, buf, len, cursor);
            break;
        }
        case IN_CTRL_L:
            console_clear();
            redraw(prompt, buf, len, cursor);
            break;
        default:
            break;
        }
    }
}

void shell_init(void) {
    cwd = fs_root();
    last_status = 0;
    exit_requested = false;
    history_count = 0;
    memset(vars, 0, sizeof vars);
    memset(aliases, 0, sizeof aliases);

    var_set("PATH", "/bin");
    var_set("PWD", "/");
    var_set("HOME", "/");
    var_set("USER", "root");
    var_set("SHELL", "/bin/conch");
    var_set("TERM", "spiral-vga");
    var_set("OS", SPIRAL_SYSNAME);

    strcpy(aliases[0].name, "ll"); strcpy(aliases[0].value, "ls -l");
    strcpy(aliases[1].name, "la"); strcpy(aliases[1].value, "ls -a");
    strcpy(aliases[2].name, ".."); strcpy(aliases[2].value, "cd ..");
}

/* ------------------------------------------------- desktop terminal hooks */

void shell_prompt(char *buf, size_t cap) { make_prompt(buf, cap); }
void shell_history_add(const char *line) { if (line && *line) history_add(line); }
int shell_history_count(void) { return history_count; }
const char *shell_history_line(int i) {
    if (i < 0 || i >= history_count) return "";
    return history[i];
}

void shell_run(void) {
    kprintf("\033[1mconch\033[0m %s - type \033[1mhelp\033[0m for builtins, "
            "\033[1mcompat\033[0m for the compatibility matrix\n\n", SPIRAL_VERSION);

    while (!exit_requested) {
        char line[1024];
        char prompt[400];
        make_prompt(prompt, sizeof prompt);
        int n = readline(prompt, line, sizeof line);
        if (n == -2) continue;
        if (n <= 0) continue;
        shell_exec_line(line, stream_console(), stream_console(), stream_console());
    }

    kprintf("\nconch: session ended. halt, poweroff or reboot to stop the machine.\n");
    for (;;) cpu_hlt();
}
