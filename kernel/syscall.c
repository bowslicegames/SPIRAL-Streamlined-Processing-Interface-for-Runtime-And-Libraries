/* Spiral - Linux and Darwin syscall personalities */
#include "proc.h"
#include "net.h"
#include "spinlock.h"

/* ------------------------------------------------------------ fd plumbing */

#define fdtab (current_proc->fds)
#define fd_sock (current_proc->fd_sock)

static inline uint16_t fd_be16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
static bool trace_on;
static uint64_t logged[8];
static spinlock_t logged_lock;

void syscall_set_trace(bool on) { trace_on = on; }
bool syscall_get_trace(void) { return trace_on; }

static int sock_fd_alloc(int sid) {
    for (int i = 3; i < 16; i++) {
        if (!fdtab[i].used && fd_sock[i] < 0) {
            fdtab[i].used = true;
            fdtab[i].node = NULL;
            fdtab[i].off = 0;
            fdtab[i].flags = 0;
            fd_sock[i] = sid;
            return i;
        }
    }
    cpu_sti();
    net_close(sid);
    cpu_cli();
    return -EMFILE;
}

static int sock_fd_id(int fd) {
    if (fd < 3 || fd >= 16) return -1;
    return fd_sock[fd];
}

static bool copy_sockaddr(uint64_t ptr, uint64_t plen, uint8_t ip[4], uint16_t *port) {
    if (!ptr) return false;
    if (plen < 16 || !user_range_ok(ptr, 16)) return false;
    uint8_t sa[16];
    if (user_copy_from(sa, ptr, 16) < 0) return false;
    if (*(uint16_t *)(sa + 0) != 2) return false;      /* AF_INET */
    if (port) *port = fd_be16(*(uint16_t *)(sa + 2));
    if (ip) memcpy(ip, sa + 4, 4);
    return true;
}

static long put_sockaddr(uint64_t addr, uint64_t lenptr, const uint8_t ip[4],
                         uint16_t port) {
    if (!addr) return 0;
    uint8_t sa[16];
    memset(sa, 0, sizeof sa);
    *(uint16_t *)(sa + 0) = 2;
    *(uint16_t *)(sa + 2) = fd_be16(port);
    memcpy(sa + 4, ip, 4);
    uint32_t want = 16;
    if (lenptr) {
        if (!user_range_writable(lenptr, 4)) return -EFAULT;
        if (user_copy_from(&want, lenptr, 4) < 0) return -EFAULT;
    }
    size_t copy = want < 16 ? want : 16;
    if (copy && user_copy_to(addr, sa, copy) < 0) return -EFAULT;
    if (lenptr) {
        uint32_t l = 16;
        if (user_copy_to(lenptr, &l, 4) < 0) return -EFAULT;
    }
    return 0;
}

static int fd_alloc(fs_node *node, int flags) {
    for (int i = 3; i < 16; i++) {
        if (!fdtab[i].used && fd_sock[i] < 0) {
            fdtab[i].used = true;
            fdtab[i].node = node;
            fdtab[i].off = 0;
            fdtab[i].flags = flags;
            fd_sock[i] = -1;
            return i;
        }
    }
    return -EMFILE;
}

static fs_node *fd_lookup(int fd, uint64_t *off) {
    if (fd < 3 || fd >= 16) return NULL;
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

/* write(2) for every descriptor class.  Files use the descriptor's own offset
 * (and append when opened with O_APPEND), sockets go through the network
 * stack and fds 1/2 go to the process streams.  writev shares this path, so a
 * descriptor means the same thing in both calls. */
static long write_fd(int fd, uint64_t buf, uint64_t count) {
    proc_t *p = current_proc;
    if (!count) return 0;
    if (fd == 1 || fd == 2)
        return write_common(fd == 1 ? p->out : p->err, buf, count);
    int sid = sock_fd_id(fd);
    if (sid >= 0) {
        if (!user_range_ok(buf, count)) return -EFAULT;
        cpu_sti();
        long n = net_send(sid, (const void *)buf, count);
        cpu_cli();
        return n < 0 ? -EAGAIN : n;
    }
    fs_node *f = fd_lookup(fd, NULL);
    if (!f) return -EBADF;
    if (!user_range_ok(buf, count)) return -EFAULT;
    uint64_t off = fdtab[fd].off;
    if (fdtab[fd].flags & 02000) off = f->size;   /* O_APPEND */
    long n = fs_write(f, off, (const void *)buf, count);
    if (n > 0) fdtab[fd].off = off + (uint64_t)n;
    return n;
}

/* sched_yield is a real yield: the frame is saved like a preemption and the
 * next ready process runs; proc.c performs the switch because it owns the
 * register frame. */
static bool yield_pending;

bool syscall_take_yield(void) {
    bool y = yield_pending;
    yield_pending = false;
    return y;
}

static void fill_stat(uint8_t *st, fs_node *n) {
    memset(st, 0, 144);
    if (!n) return;
    *(uint64_t *)(st + 8) = n->inode;
    *(uint64_t *)(st + 16) = n->type == FS_DIR ? 2 : 1;
    *(uint32_t *)(st + 24) = (n->type == FS_DIR ? 0040000u : 0100000u) |
                            (n->mode & 07777u);
    *(uint32_t *)(st + 28) = n->uid;
    *(uint32_t *)(st + 32) = n->gid;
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
        int rsid = sock_fd_id((int)a0);
        if (rsid >= 0) {
            cpu_sti();
            long n = net_recv(rsid, (void *)a1, a2, 8000);
            cpu_cli();
            return n < 0 ? -EAGAIN : n;
        }
        uint64_t off = 0;
        fs_node *f = fd_lookup((int)a0, &off);
        if (!f) return -EBADF;
        long n = fs_read(f, off, (void *)a1, a2);
        if (n > 0) fdtab[a0].off += (uint64_t)n;
        return n;
    }
    case 1: /* write */
        return write_fd((int)a0, a1, a2);
    case 3: { /* close */
        if (a0 < 3 || a0 >= 16) return -EBADF;
            if (fd_sock[a0] >= 0) {
            int sid = fd_sock[a0];
            fd_sock[a0] = -1;
            fdtab[a0].used = false;
            cpu_sti();
            net_close(sid);
            cpu_cli();
            return 0;
        }
        if (!fdtab[a0].used) return -EBADF;
        fdtab[a0].used = false;
        fdtab[a0].node = NULL;
        return 0;
    }
    case 5:   /* fstat */
    case 262: { /* newfstatat: use the path when given */
        uint8_t st[144];
        fs_node *n = NULL;
        if (nr == 5) {
            if (a0 < 3) {
                /* stdin/stdout/stderr are character devices; a zeroed inode
                 * would describe a regular empty file instead. */
                memset(st, 0, sizeof st);
                *(uint64_t *)(st + 8) = (uint64_t)a0 + 1;
                *(uint64_t *)(st + 16) = 1;
                *(uint32_t *)(st + 24) = 0020600u;   /* S_IFCHR | 0600 */
                return user_copy_to(a2, st, sizeof st);
            }
            if (sock_fd_id((int)a0) >= 0) n = NULL;   /* socket: zeroed stat */
            else n = fd_lookup((int)a0, NULL);
            if (!n && sock_fd_id((int)a0) < 0) return -EBADF;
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
        if (sock_fd_id((int)a0) >= 0) return -ESPIPE;
        fs_node *f = fd_lookup((int)a0, NULL);
        if (!f) return -EBADF;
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
    case 11: /* munmap: release the frames, keep the address-space bookkeeping */
        return user_unmap(a0, a1);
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
    /* Signals are not implemented: refusing is honest, returning success
     * would tell a program that installed a handler it will never run. */
    case 13: case 14: return -ENOSYS;   /* rt_sigaction / rt_sigprocmask */
    case 16: return -ENOTTY;      /* ioctl */
    case 20: { /* writev: same descriptor semantics as write */
        if (a2 > 1024) return -EINVAL;
        long total = 0;
        for (uint64_t i = 0; i < a2; i++) {
            uint64_t iov[2];
            if (user_copy_from(iov, a1 + i * 16, 16) < 0) return total ? total : -EFAULT;
            long n = write_fd((int)a0, iov[0], iov[1]);
            if (n < 0) return total ? total : n;
            total += n;
        }
        return total;
    }
    case 21: { /* access: checked against the real uid, as Linux does */
        char path[256];
        if (copy_user_string(a0, path, sizeof path) < 0) return -EFAULT;
        fs_node *n = fs_resolve(p->cwd, path);
        if (!n) return -ENOENT;
        if ((a1 & 7) == 0) return 0;   /* F_OK */
        return fs_permitted(n, p->uid, p->gid, (int)(a1 & 7), p->uid == 0)
               ? 0 : -EACCES;
    }
    case 24: yield_pending = true; return 0; /* sched_yield */
    case 35: { /* nanosleep */
        struct { int64_t sec, nsec; } ts;
        if (user_copy_from(&ts, a0, sizeof ts) < 0) return -EFAULT;
        uint64_t ms = (uint64_t)ts.sec * 1000 + (uint64_t)ts.nsec / 1000000;
        arch_sleep_ms(ms);
        return 0;
    }
    case 39: return p->pid;
    case 59: { /* execve */
        char path[256];
        if (copy_user_string(a0, path, sizeof path) < 0) return -EFAULT;
        return proc_execve(path, a1, a2);
    }
    case 90: { /* chmod */
        char path[256];
        if (copy_user_string(a0, path, sizeof path) < 0) return -EFAULT;
        fs_node *n = fs_resolve(p->cwd, path);
        if (!n) return -ENOENT;
        if (p->euid != 0 && p->euid != n->uid) return -1;  /* EPERM */
        return fs_chmod(n, (uint32_t)a1);
    }
    case 91: { /* fchmod */
        fs_node *n = fd_lookup((int)a0, NULL);
        if (!n) return -EBADF;
        if (p->euid != 0 && p->euid != n->uid) return -1;
        return fs_chmod(n, (uint32_t)a1);
    }
    case 92: { /* chown: root only */
        if (p->euid != 0) return -1;
        char path[256];
        if (copy_user_string(a0, path, sizeof path) < 0) return -EFAULT;
        fs_node *n = fs_resolve(p->cwd, path);
        if (!n) return -ENOENT;
        return fs_chown(n, (uint32_t)a1, (uint32_t)a2);
    }
    case 93: { /* fchown: root only */
        if (p->euid != 0) return -1;
        fs_node *n = fd_lookup((int)a0, NULL);
        if (!n) return -EBADF;
        return fs_chown(n, (uint32_t)a1, (uint32_t)a2);
    }
    case 57: return proc_fork(); /* fork */
    case 60:
    case 231:
        proc_exit((int)(a0 & 0xFF));
    case 61: { /* wait4 */
        if (a1 && !user_range_writable(a1, 4)) return -EFAULT;
        int status = 0;
        int got = proc_wait((int)a0, &status, (a2 & 1) != 0);
        if (got > 0) {
            int wstatus = (status & 0xFF) << 8; /* POSIX WEXITSTATUS encoding */
            if (a1 && user_copy_to(a1, &wstatus, 4) < 0) return -EFAULT;
        }
        return got;
    }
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
    case 102: return p->uid;                       /* getuid  */
    case 107: return p->euid;                      /* geteuid */
    case 104: return p->gid;                       /* getgid  */
    case 108: return p->egid;                      /* getegid */
    case 105: return proc_setuid((uint32_t)a0);    /* setuid  */
    case 106: return proc_setgid((uint32_t)a0);    /* setgid  */
    case 140: return proc_get_nice(0, (int)a0);    /* getpriority */
    case 141: return proc_set_nice(0, (int)a1, (int)a2); /* setpriority */
    case 110: return p->parent ? p->parent->pid : 0;   /* ppid */
    case 158: { /* arch_prctl */
        if (a0 == 0x1002) {
            p->fs_base = a1;
            wrmsr(0xC0000100, a1);
            return 0;
        }
        if (a0 == 0x1001) return user_copy_to(a1, &p->fs_base, 8);
        if (a0 == 0x1003) {
            p->gs_base = a1;
            wrmsr(0xC0000101, a1);
            return 0;
        }
        return -EINVAL;
    }
    case 186: return p->pid; /* gettid */
    case 202: return -ENOSYS; /* futex: no thread support, so no wakeups */
    case 218: return p->pid; /* set_tid_address */
    case 228: { /* clock_gettime */
        uint64_t ms = arch_ticks_ms();
        int64_t ts[2] = { (int64_t)(ms / 1000), (int64_t)((ms % 1000) * 1000000) };
        return user_copy_to(a1, ts, sizeof ts);
    }
    case 257: { /* openat */
        char path[256];
        if (copy_user_string(a1, path, sizeof path) < 0) return -EFAULT;
        bool created = false;
        fs_node *n = fs_resolve(p->cwd, path);
        if (!n) {
            if (!(a2 & 0100)) return -ENOENT;
            int rc = fs_create_at(p->cwd, path, &n);
            if (rc < 0) return rc;
            created = true;
        } else if (n->type == FS_DIR) {
            return -EISDIR;
        } else {
            int need = (a2 & 3) == 0 ? 4 : ((a2 & 3) == 1 ? 2 : 6);
            if (!fs_permitted(n, p->euid, p->egid, need, p->euid == 0))
                return -EACCES;
            if (a2 & 01000) fs_truncate(n);
        }
        if (created) {           /* a file created by a user belongs to it */
            n->uid = p->euid;
            n->gid = p->egid;
        }
        {
            int fd = fd_alloc(n, (int)a2);
            if (fd >= 0 && (a2 & 02000)) fdtab[fd].off = n->size;  /* O_APPEND */
            return fd;
        }
    }
    case 41: { /* socket */
        if (a0 != 2) return -EINVAL;                 /* AF_INET */
        int type = (int)(a1 & 0xF);
        if (type != 1 && type != 2) return -EINVAL;  /* SOCK_STREAM / SOCK_DGRAM */
        int sid = net_socket(type == 1 ? NET_TCP : NET_UDP);
        if (sid < 0) return -ENETUNREACH;
        return sock_fd_alloc(sid);
    }
    case 42: { /* connect */
        int sid = sock_fd_id((int)a0);
        if (sid < 0) return -EBADF;
        uint8_t ip[4];
        uint16_t port = 0;
        if (!copy_sockaddr(a1, a2, ip, &port)) return -EINVAL;
        cpu_sti();
        int rc = net_connect(sid, ip, port, 8000);
        cpu_cli();
        return rc < 0 ? -ECONNREFUSED : 0;
    }
    case 43: { /* accept */
        int sid = sock_fd_id((int)a0);
        if (sid < 0) return -EBADF;
        uint8_t peer[4];
        uint16_t port = 0;
        cpu_sti();
        int child = net_accept(sid, peer, &port, 30000);
        cpu_cli();
        if (child < 0) return -EAGAIN;
        int fd = sock_fd_alloc(child);
        if (fd < 0) return fd;
        long rc = put_sockaddr(a1, a2, peer, port);
        if (rc < 0) {
            net_close(child);
            fd_sock[fd] = -1;
            fdtab[fd].used = false;
            return rc;
        }
        return fd;
    }
    case 44: { /* sendto */
        int sid = sock_fd_id((int)a0);
        if (sid < 0) return -EBADF;
        if (!user_range_ok(a1, a2)) return -EFAULT;
        cpu_sti();
        if (a4) {
            uint8_t ip[4];
            uint16_t port = 0;
            if (!copy_sockaddr(a4, a5, ip, &port)) { cpu_cli(); return -EINVAL; }
            long n = net_sendto(sid, (const void *)a1, a2, ip, port);
            cpu_cli();
            return n < 0 ? -EAGAIN : n;
        }
        long n = net_send(sid, (const void *)a1, a2);
        cpu_cli();
        return n < 0 ? -EAGAIN : n;
    }
    case 45: { /* recvfrom */
        int sid = sock_fd_id((int)a0);
        if (sid < 0) return -EBADF;
        if (!user_range_writable(a1, a2)) return -EFAULT;
        uint8_t ip[4];
        uint16_t port = 0;
        cpu_sti();
        long n = net_recvfrom(sid, (void *)a1, a2, ip, &port, 8000);
        cpu_cli();
        if (n < 0) return -EAGAIN;
        if (a4) {
            long rc = put_sockaddr(a4, a5, ip, port);
            if (rc < 0) return rc;
        }
        return n;
    }
    case 48: { /* shutdown: half-close, the descriptor stays open */
        int sid = sock_fd_id((int)a0);
        if (sid < 0) return -EBADF;
        if (a1 != 0 && a1 != 1 && a1 != 2) return -EINVAL;
        cpu_sti();
        int rc = net_shutdown(sid, (int)a1);
        cpu_cli();
        return rc < 0 ? -ENOTCONN : 0;
    }
    case 49: { /* bind */
        int sid = sock_fd_id((int)a0);
        if (sid < 0) return -EBADF;
        uint16_t port = 0;
        if (!copy_sockaddr(a1, a2, NULL, &port)) return -EINVAL;
        return net_bind(sid, port) < 0 ? -EINVAL : 0;
    }
    case 50: { /* listen */
        int sid = sock_fd_id((int)a0);
        if (sid < 0) return -EBADF;
        return net_listen(sid) < 0 ? -EINVAL : 0;
    }
    case 51: { /* getsockname */
        int sid = sock_fd_id((int)a0);
        if (sid < 0) return -EBADF;
        const net_info_t *ni = net_info();
        uint8_t zero[4] = { 0, 0, 0, 0 };
        int port = net_local_port(sid);
        return put_sockaddr(a1, a2, ni && ni->present ? ni->ip : zero, (uint16_t)port);
    }
    case 52: { /* getpeername */
        int sid = sock_fd_id((int)a0);
        if (sid < 0) return -EBADF;
        net_sock_row_t rows[NET_MAX_SOCKETS];
        int count = net_sockets_snapshot(rows, NET_MAX_SOCKETS);
        for (int i = 0; i < count; i++) {
            if (rows[i].id != sid) continue;
            if (!(rows[i].peer[0] | rows[i].peer[1] | rows[i].peer[2] | rows[i].peer[3]))
                return -ENOTCONN;
            return put_sockaddr(a1, a2, rows[i].peer, rows[i].rport);
        }
        return -ENOTCONN;
    }
    case 53: return -EOPNOTSUPP;   /* socketpair */
    /* No socket option is modelled; claiming success would hide that. */
    case 54: return -EOPNOTSUPP;   /* setsockopt */
    case 55: return -EOPNOTSUPP;   /* getsockopt */
    case 2: { /* legacy open */
        char path[256];
        if (copy_user_string(a0, path, sizeof path) < 0) return -EFAULT;
        bool created = false;
        fs_node *n = fs_resolve(p->cwd, path);
        if (!n) {
            if (!(a1 & 0100)) return -ENOENT;
            int rc = fs_create_at(p->cwd, path, &n);
            if (rc < 0) return rc;
            created = true;
        } else if (n->type == FS_DIR) {
            return -EISDIR;
        } else {
            int need = (a1 & 3) == 0 ? 4 : ((a1 & 3) == 1 ? 2 : 6);
            if (!fs_permitted(n, p->euid, p->egid, need, p->euid == 0))
                return -EACCES;
            if (a1 & 01000) fs_truncate(n);
        }
        if (created) {
            n->uid = p->euid;
            n->gid = p->egid;
        }
        {
            int fd = fd_alloc(n, (int)a1);
            if (fd >= 0 && (a1 & 02000)) fdtab[fd].off = n->size;  /* O_APPEND */
            return fd;
        }
    }
    case 318: { /* getrandom: CPU generator when present, mixed either way */
        if (!a1) return 0;
        if (!a0 || !user_range_writable(a0, a1)) return -EFAULT;
        uint8_t tmp[256];
        size_t n = a1 > sizeof tmp ? sizeof tmp : (size_t)a1;
        arch_random_bytes(tmp, n);
        /* user_copy_to returns 0 on success; getrandom reports the count. */
        if (user_copy_to(a0, tmp, n) < 0) return -EFAULT;
        return (long)n;
    }
    case 334: return -ENOSYS; /* rseq: not implemented */
    case 302: return -ENOSYS; /* prlimit64: no resource limits modelled */
    default: {
        if (nr < 512) {
            uint64_t bit = 1ULL << (nr % 64);
            bool first = false;
            spin_lock(&logged_lock);
            if (!(logged[nr / 64] & bit)) {
                logged[nr / 64] |= bit;
                first = true;
            }
            spin_unlock(&logged_lock);
            if (first)
                kprintf("\033[33m[syscall]\033[0m pid %d requested unimplemented linux syscall %lu\n",
                        p->pid, nr);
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
