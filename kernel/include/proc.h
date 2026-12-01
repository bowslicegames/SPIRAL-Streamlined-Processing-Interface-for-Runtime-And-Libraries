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

typedef struct proc {
    int pid;
    persona_t persona;
    stream_t *in, *out, *err;
    fs_node *cwd;
    uint64_t entry;
    uint64_t user_rsp;
    uint64_t brk_start, brk;
    uint64_t image_base, image_size;
    uint64_t fs_base;
    uint64_t mmap_next;
    uint64_t start_cycles;
    uint32_t last_error;
    int exit_code;
    bool exited;
    bool completed;   /* persona finished synchronously (DEX VM) */
    char name[80];
    char cmdline[256];
    char **argv;
    int argc;
    /* windows personality */
    uint64_t teb_addr;
    uint64_t command_line_addr;
    uint64_t thunk_base;
} proc_t;

extern proc_t *current_proc;

void proc_init(void);
void proc_reset(void);
int  proc_run(fs_node *file, int argc, char **argv, fs_node *cwd,
              stream_t *in, stream_t *out, stream_t *err, const char *cmdline);
void proc_exit(int code) __attribute__((noreturn));
void proc_user_fault(regs_t *r) __attribute__((noreturn));
void proc_user_kill(regs_t *r) __attribute__((noreturn));

/* user address space */
int      user_protect(uint64_t va, size_t len, uint64_t flags);
int      user_ensure(uint64_t va, size_t len, uint64_t flags);
bool     user_range_ok(uint64_t va, size_t len);
bool     user_range_writable(uint64_t va, size_t len);
int      user_copy_to(uint64_t va, const void *src, size_t len);
int      user_copy_from(void *dst, uint64_t va, size_t len);
int      user_zero(uint64_t va, size_t len);
void     user_reset(void);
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

#endif
