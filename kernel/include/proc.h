/* Spiral - processes, user address space and binary loaders */
#ifndef SPIRAL_PROC_H
#define SPIRAL_PROC_H

#include "kernel.h"
#include "fs.h"

typedef enum {
    PERSONA_LINUX = 1,
    PERSONA_DARWIN,
    PERSONA_WINDOWS,
    PERSONA_ANDROID,
} persona_t;

#define USER_BASE       0x00400000ULL
#define USER_STACK_TOP  0x80000000ULL
#define USER_LIMIT      0x80000000ULL

#define UPROT_READ  0x1
#define UPROT_WRITE 0x2
#define UPROT_EXEC  0x4

#define MAX_PROCS 16

/* Guard word stored immediately below each kernel stack.  A frame that grows
 * past the 16 KiB stack has to overwrite it before it can reach another
 * object, so the check in proc_activate()/proc_free_slot() catches the class
 * of overflow the compiler canary cannot see (a frame larger than its slot). */
#define PROC_KSTACK_GUARD 0x50524F434B535447ULL   /* "PROCSTKG" */

typedef struct addrspace addrspace_t;

typedef enum {
    PROC_FREE = 0,
    PROC_READY,
    PROC_RUNNING,
    PROC_WAITING,
    PROC_ZOMBIE,
} proc_state_t;

typedef struct {
    uint64_t rsp, rbx, rbp, r12, r13, r14, r15, rip;
} kernel_ctx_t;

typedef struct {
    bool used;
    fs_node *node;
    uint64_t off;
    int flags;
} proc_fd_t;

typedef struct proc {
    int pid;
    proc_state_t state;
    addrspace_t *as;
    uint64_t kstack_guard;
    uint8_t kstack[16384] __attribute__((aligned(16)));
    uint8_t fpu[512] __attribute__((aligned(16)));
    regs_t tf;
    struct proc *parent;
    persona_t persona;
    stream_t *in, *out, *err;
    fs_node *cwd;
    uint64_t entry;
    uint64_t user_rsp;
    uint64_t brk_start, brk;
    uint64_t image_base, image_size;
    uint64_t fs_base;
    uint64_t gs_base;
    uint64_t user_syscall_rsp;
    /* Credentials are per-process and inherited across fork/exec.  The
     * initial context is root; a process can only lose privilege. */
    uint32_t uid, euid, gid, egid;
    /* Scheduling: smaller nice runs first.  wait_ticks is the aging credit
     * that keeps a low-priority process from starving. */
    int      nice;
    uint64_t wait_ticks;
    kernel_ctx_t wait_ctx;
    uint64_t mmap_next;
    proc_fd_t fds[16];
    int fd_sock[16];
    uint64_t start_cycles;
    uint32_t last_error;
    int exit_code;
    bool exited;
    bool completed;   /* persona finished synchronously (DEX VM) */
    char name[80];
    char cmdline[256];
    /* Stable storage for argv after execve: the syscall's argument strings
     * live on its kernel stack and cannot be pointed at after it returns. */
    char argstore[8][128];
    char *argv_store[9];
    char **argv;
    int argc;
    /* windows personality */
    uint64_t teb_addr;
    uint64_t command_line_addr;
    uint64_t thunk_base;
} proc_t;

extern proc_t *current_proc;

typedef struct {
    int pid;
    persona_t persona;
    proc_state_t state;
    bool current;
    char name[80];
} proc_info_t;

void proc_init(void);
int  proc_list(proc_info_t *out, int max);
uint64_t proc_stack_guard_checks(void);
void proc_reset(void);
int  proc_run(fs_node *file, int argc, char **argv, fs_node *cwd,
              stream_t *in, stream_t *out, stream_t *err, const char *cmdline);
void proc_exit(int code) __attribute__((noreturn));
void proc_timer_tick(regs_t *r);
int  proc_fork(void);
int  proc_wait(int pid, int *status, bool nohang);
/* Replace the current image in place.  Returns 0 when the frame has been
 * pointed at the new entry point; on failure the old image is untouched. */
long proc_execve(const char *path, uint64_t uargv, uint64_t uenvp);
int  proc_setuid(uint32_t uid);
int  proc_setgid(uint32_t gid);
int  proc_set_nice(int which, int who, int nice);
int  proc_get_nice(int which, int who);
bool proc_exec_selftest(void);
bool sched_priority_selftest(void);
bool cred_selftest(void);
extern uint64_t syscall_saved_rip, syscall_saved_rsp;
extern uint64_t syscall_saved_rbx, syscall_saved_rbp;
extern uint64_t syscall_saved_r12, syscall_saved_r13, syscall_saved_r14, syscall_saved_r15;
void proc_user_fault(regs_t *r) __attribute__((noreturn));
void proc_user_kill(regs_t *r) __attribute__((noreturn));

/* user address space */
int      user_protect(uint64_t va, size_t len, uint64_t flags);
int      user_ensure(uint64_t va, size_t len, uint64_t flags);
int      user_unmap(uint64_t va, size_t len);
bool     user_range_ok(uint64_t va, size_t len);
bool     user_range_writable(uint64_t va, size_t len);
int      user_copy_to(uint64_t va, const void *src, size_t len);
int      user_copy_from(void *dst, uint64_t va, size_t len);
int      user_image_write(uint64_t va, const void *src, size_t len);
int      user_image_zero(uint64_t va, size_t len);
void     user_reset(void);
bool     user_space_selftest(void);
bool     user_unmap_selftest(void);
uint64_t user_setup_unix_stack(int argc, char **argv, uint64_t entry, const char *extra);
void     user_flush_tlb(void);

/* loaders */
int elf_load(fs_node *file, proc_t *p, char *err, size_t errlen);
int pe_load(fs_node *file, proc_t *p, char *err, size_t errlen);
int macho_load(fs_node *file, proc_t *p, char *err, size_t errlen);
int android_run(fs_node *file, proc_t *p, char *err, size_t errlen);

/* syscall personalities */
long linux_syscall(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                   uint64_t a4, uint64_t a5);
long darwin_syscall(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                    uint64_t a4, uint64_t a5);
long win32_syscall(uint64_t id, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                   uint64_t a4, uint64_t a5);

void syscall_set_trace(bool on);
bool syscall_get_trace(void);
/* True once per sched_yield request; consumed by syscall_dispatch_frame. */
bool syscall_take_yield(void);

#endif
