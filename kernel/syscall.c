/* Spiral - Linux and Darwin syscall personalities */
#include "proc.h"

/* ------------------------------------------------------------ fd plumbing */

typedef struct {
    int pid;
    fs_node *node;
    uint64_t off;
    int flags;
    bool used;
} fd_entry;

static fd_entry fdtab[16];
static int fd_pid = -1;
static bool trace_on;
static uint64_t logged[8];

void syscall_set_trace(bool on) { trace_on = on; }
bool syscall_get_trace(void) { return trace_on; }

static void fd_sync(void) {
    if (!current_proc) return;
    if (fd_pid != current_proc->pid) {
        memset(fdtab, 0, sizeof fdtab);
        fd_pid = current_proc->pid;
    }
}

static int fd_alloc(fs_node *node, int flags) {
    fd_sync();
    for (int i = 3; i < 16; i++) {
        if (!fdtab[i].used) {
            fdtab[i].used = true;
            fdtab[i].node = node;
            fdtab[i].off = 0;
            fdtab[i].flags = flags;
            return i;
        }
    }
    return -EMFILE;
}

static fs_node *fd_lookup(int fd, uint64_t *off) {
    if (fd < 3 || fd >= 16) return NULL;
    fd_sync();
    if (!fdtab[fd].used) return NULL;
    if (off) *off = fdtab[fd].off;
    return fdtab[fd].node;
}

static int copy_user_string(uint64_t ptr, char *buf, size_t cap) {
    if (!cap) return -EINVAL;
    for (size_t i = 0; i + 1 < cap; i++) {
        if (!user_range_ok(ptr + i, 1)) return -EFAULT;
        char c = *(const char *)(ptr + i);
        buf[i] = c;
        if (!c) return 0;
    }
    buf[cap - 1] = 0;
    return -ENAMETOOLONG;
}

static long write_common(stream_t *out, uint64_t buf, uint64_t count) {
    if (!count) return 0;
    if (!user_range_ok(buf, count)) return -EFAULT;
    return stream_write(out, (const void *)buf, count);
}

static void fill_stat(uint8_t *st, fs_node *n) {
    memset(st, 0, 144);
    if (!n) return;
    *(uint64_t *)(st + 8) = n->inode;
    *(uint64_t *)(st + 16) = n->type == FS_DIR ? 2 : 1;
    *(uint32_t *)(st + 24) = (n->type == FS_DIR ? 0040755u : 0100644u);
    *(uint64_t *)(st + 48) = n->size;
    *(uint64_t *)(st + 56) = 4096;
    *(uint64_t *)(st + 64) = (n->size + 511) / 512;
}

static void uname_fill(char *buf) {
    const char *fields[6] = { SPIRAL_SYSNAME, "spiral", SPIRAL_VERSION,
                              "spiral-" SPIRAL_VERSION, SPIRAL_ARCH, "(none)" };
    for (int i = 0; i < 6; i++) {
        memset(buf + i * 65, 0, 65);
        strncpy(buf + i * 65, fields[i], 64);
    }
}

/* ------------------------------------------------------------ Linux ABI */

long linux_syscall(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                   uint64_t a3, uint64_t a4, uint64_t a5) {
    proc_t *p = current_proc;
    if (!p) return -ENOSYS;

    if (trace_on) kprintf("\033[35m[pid %d] syscall %lu(%lx, %lx, %lx)\033[0m\n",
                          p->pid, nr, a0, a1, a2);

    switch (nr) {
    case 0: { /* read */
        if (!a2) return 0;
        if (!user_range_writable(a1, a2)) return -EFAULT;
        if (a0 == 0) {
            cpu_sti();
            long n = stream_read(p->in, (void *)a1, a2);
            cpu_cli();
            return n;
        }
        uint64_t off = 0;
        fs_node *f = fd_lookup((int)a0, &off);
        if (!f) return -EBADF;
        long n = fs_read(f, off, (void *)a1, a2);
        if (n > 0) fdtab[a0].off += (uint64_t)n;
        return n;
    }
    case 1: { /* write */
        if (a0 == 1) return write_common(p->out, a1, a2);
        if (a0 == 2) return write_common(p->err, a1, a2);
        {
            fs_node *f = fd_lookup((int)a0, NULL);
            if (!f) return -EBADF;
            if (!user_range_ok(a1, a2)) return -EFAULT;
            return fs_write(f, f->size, (const void *)a1, a2);
        }
    }
    case 3: { /* close */
        if (a0 < 3 || a0 >= 16) return -EBADF;
        fd_sync();
        fdtab[a0].used = false;
        fdtab[a0].node = NULL;
        return 0;
    }
    case 5:   /* fstat */
    case 262: { /* newfstatat: use the path when given */
        uint8_t st[144];
        fs_node *n = NULL;
        if (nr == 5) {
            if (a0 < 3) n = NULL;
            else n = fd_lookup((int)a0, NULL);
            if (!n && a0 >= 3) return -EBADF;
        } else {
            char path[256];
            if (copy_user_string(a1, path, sizeof path) < 0) return -EFAULT;
            n = fs_resolve(p->cwd, path);
            if (!n) return -ENOENT;
        }
        fill_stat(st, n);
        return user_copy_to(a2, st, sizeof st);
    }
    case 8: { /* lseek */
        fs_node *f = fd_lookup((int)a0, NULL);
        if (!f) return -EBADF;
        fd_sync();
        int64_t off = (int64_t)a1;
        if (a2 == 0) fdtab[a0].off = (uint64_t)off;
        else if (a2 == 1) fdtab[a0].off += (uint64_t)off;
        else if (a2 == 2) fdtab[a0].off = f->size;
        return (long)fdtab[a0].off;
    }
    case 9: { /* mmap (anonymous) */
        if (!a1) return -EINVAL;
        uint64_t len = ALIGN_UP(a1, PAGE_SIZE);
        uint64_t prot = UPROT_READ;
        if (a2 & 2) prot |= UPROT_WRITE;
        if (a2 & 4) prot |= UPROT_EXEC;
        uint64_t base = p->mmap_next;
        if (base + len >= USER_LIMIT) return -ENOMEM;
        int rc = user_ensure(base, len, prot);
        if (rc < 0) return -ENOMEM;
        p->mmap_next = base + len + PAGE_SIZE;
        return (long)base;
    }
    case 10: { /* mprotect */
        if (a0 < USER_BASE || a0 >= USER_LIMIT || a0 + a1 < a0 || a0 + a1 > USER_LIMIT)
            return -EINVAL;
        return user_protect(a0, a1, (a2 & 2 ? UPROT_WRITE : 0) | UPROT_READ |
                                        (a2 & 4 ? UPROT_EXEC : 0));
    }
    case 11: /* munmap: pages stay reserved for the process lifetime */
        return 0;
    case 12: { /* brk */
        uint64_t want = a0;
        if (!want) return (long)p->brk;
        if (want < p->brk_start) return (long)p->brk;
        if (want >= 0x40000000ULL) return -ENOMEM;
        if (want > p->brk) {
            int rc = user_ensure(p->brk, want - p->brk, UPROT_READ | UPROT_WRITE);
            if (rc < 0) return -ENOMEM;
        }
        p->brk = want;
        return (long)p->brk;
    }
    case 13: case 14: return 0;   /* rt_sigaction / rt_sigprocmask */
    case 16: return -ENOTTY;      /* ioctl */
    case 20: { /* writev */
        long total = 0;
        for (uint64_t i = 0; i < a2; i++) {
            uint64_t iov[2];
            if (user_copy_from(iov, a1 + i * 16, 16) < 0) return -EFAULT;
            long n = write_common(p->out, iov[0], iov[1]);
            if (n < 0) return n;
            total += n;
        }
        return total;
    }
    case 21: { /* access */
        char path[256];
        if (copy_user_string(a0, path, sizeof path) < 0) return -EFAULT;
        return fs_resolve(p->cwd, path) ? 0 : -ENOENT;
    }
    case 24: return 0; /* sched_yield */
    case 35: { /* nanosleep */
        struct { int64_t sec, nsec; } ts;
        if (user_copy_from(&ts, a0, sizeof ts) < 0) return -EFAULT;
        uint64_t ms = (uint64_t)ts.sec * 1000 + (uint64_t)ts.nsec / 1000000;
        arch_sleep_ms(ms);
        return 0;
    }
    case 39: return p->pid;
    case 60:
    case 231:
        proc_exit((int)(a0 & 0xFF));
    case 63: { /* uname */
        char buf[390];
        uname_fill(buf);
        return user_copy_to(a0, buf, sizeof buf);
    }
    case 79: { /* getcwd */
        char path[256];
        if (fs_path(p->cwd, path, sizeof path) < 0) return -EINVAL;
        size_t n = strlen(path) + 1;
        if (a1 < n) return -ERANGE;
        if (user_copy_to(a0, path, n) < 0) return -EFAULT;
        return (long)n;
    }
    case 80: { /* chdir */
        char path[256];
        if (copy_user_string(a0, path, sizeof path) < 0) return -EFAULT;
        fs_node *d = fs_resolve(p->cwd, path);
        if (!d) return -ENOENT;
        if (d->type != FS_DIR) return -ENOTDIR;
        p->cwd = d;
        return 0;
    }
    case 102: case 107: return 0; /* uid / euid */
    case 104: case 108: return 0; /* gid / egid */
    case 110: return 1;           /* ppid */
    case 158: { /* arch_prctl */
        if (a0 == 0x1002) { p->fs_base = a1; wrmsr(0xC0000100, a1); return 0; }
        if (a0 == 0x1001) return user_copy_to(a1, &p->fs_base, 8);
        if (a0 == 0x1003) { wrmsr(0xC0000101, a1); return 0; }
        return -EINVAL;
    }
    case 186: return p->pid; /* gettid */
    case 202: return 0;      /* futex: single-threaded */
    case 218: return p->pid; /* set_tid_address */
    case 228: { /* clock_gettime */
        uint64_t ms = arch_ticks_ms();
        int64_t ts[2] = { (int64_t)(ms / 1000), (int64_t)((ms % 1000) * 1000000) };
        return user_copy_to(a1, ts, sizeof ts);
    }
    case 257: { /* openat */
        char path[256];
        if (copy_user_string(a1, path, sizeof path) < 0) return -EFAULT;
        fs_node *n = fs_resolve(p->cwd, path);
        if (!n) {
            if (!(a2 & 0100)) return -ENOENT;
            int rc = fs_create_at(p->cwd, path, &n);
            if (rc < 0) return rc;
        } else if (n->type == FS_DIR) {
            return -EISDIR;
        } else if (a2 & 01000) {
            fs_truncate(n);
        }
        return fd_alloc(n, (int)a2);
    }
    case 2: { /* legacy open */
        char path[256];
        if (copy_user_string(a0, path, sizeof path) < 0) return -EFAULT;
        fs_node *n = fs_resolve(p->cwd, path);
        if (!n) {
            if (!(a1 & 0100)) return -ENOENT;
            int rc = fs_create_at(p->cwd, path, &n);
            if (rc < 0) return rc;
        } else if (n->type == FS_DIR) {
            return -EISDIR;
        } else if (a1 & 01000) {
            fs_truncate(n);
        }
        return fd_alloc(n, (int)a1);
    }
    case 318: { /* getrandom */
        uint8_t tmp[64];
        for (size_t i = 0; i < sizeof tmp; i += 8) {
            uint64_t r = cpu_rdtsc() * 6364136223846793005ULL + (uint64_t)i;
            memcpy(tmp + i, &r, 8);
        }
        if (a1 > sizeof tmp) a1 = sizeof tmp;
        return user_copy_to(a0, tmp, a1);
    }
    case 334: return 0; /* rseq */
    case 302: return 0; /* prlimit64 */
    default: {
        if (nr < 512) {
            uint64_t bit = 1ULL << (nr % 64);
            if (!(logged[nr / 64] & bit)) {
                logged[nr / 64] |= bit;
                kprintf("\033[33m[syscall]\033[0m pid %d requested unimplemented linux syscall %lu\n",
                        p->pid, nr);
            }
        }
        return -ENOSYS;
    }
    }
}

/* ----------------------------------------------------------- Darwin ABI */

long darwin_syscall(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                    uint64_t a3, uint64_t a4, uint64_t a5) {
    proc_t *p = current_proc;
    if (!p) return -ENOSYS;
    uint64_t call = nr & 0x1FFFFFF;

    if (trace_on) kprintf("\033[35m[pid %d] darwin syscall %lu(%lx, %lx)\033[0m\n",
                          p->pid, call, a0, a1);

    switch (call) {
    case 1: proc_exit((int)(a0 & 0xFF));
    case 2: return -ENOSYS; /* fork */
    case 3: {
        if (!user_range_writable(a1, a2)) return -EFAULT;
        if ((int)a0 == 0) {
            cpu_sti();
            long n = stream_read(p->in, (void *)a1, a2);
            cpu_cli();
            return n;
        }
        uint64_t off = 0;
        fs_node *f = fd_lookup((int)a0, &off);
        if (!f) return -EBADF;
        long n = fs_read(f, off, (void *)a1, a2);
        if (n > 0) fdtab[a0].off += (uint64_t)n;
        return n;
    }
    case 4: {
        if ((int)a0 == 2) return write_common(p->err, a1, a2);
        return write_common(p->out, a1, a2);
    }
    case 5: return -ENOSYS; /* open */
    case 6: return 0;       /* close */
    case 12: {              /* chdir */
        char path[256];
        if (copy_user_string(a0, path, sizeof path) < 0) return -EFAULT;
        fs_node *d = fs_resolve(p->cwd, path);
        if (!d || d->type != FS_DIR) return -ENOENT;
        p->cwd = d;
        return 0;
    }
    case 20: return p->pid;  /* getpid */
    case 24: case 25: case 47: case 48: return 0; /* uid/euid/gid/egid */
    case 26: return -ENOSYS; /* kill */
    case 33: return 0;       /* access */
    case 90: return 0;       /* getdtablesize-ish */
    default:
        if (call < 512) {
            uint64_t bit = 1ULL << (call % 64);
            if (!(logged[call / 64] & bit)) {
                logged[call / 64] |= bit;
                kprintf("\033[33m[syscall]\033[0m pid %d requested unimplemented darwin syscall %lu\n",
                        p->pid, call);
            }
        }
        return -ENOSYS;
    }
}
