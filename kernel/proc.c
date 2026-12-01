/* Spiral - processes, ring-3 entry, user address space, syscall frame */
#include "proc.h"
#include "compat.h"

typedef struct {
    uint64_t rsp, rbx, rbp, r12, r13, r14, r15, rip;
} kernel_ctx_t;

extern int  cpu_saveland(kernel_ctx_t *ctx);
extern void cpu_longland(kernel_ctx_t *ctx) __attribute__((noreturn));
extern void syscall_entry(void);
extern uint64_t saved_user_rsp;

proc_t *current_proc;

static kernel_ctx_t kernel_return;
static proc_t proc_slot;
static int next_pid = 100;
static uint8_t user_kernel_stack[16384] __attribute__((aligned(16)));

typedef struct { uint64_t va, pa; } umap_t;
#define MAX_UMAPS 1024

/* physical address field of a page-table entry (bits 12..51) */
#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL
static umap_t umaps[MAX_UMAPS];
static int num_umaps;

/* ------------------------------------------------------- page table walk */

void user_flush_tlb(void) {
    uint64_t cr3 = arch_read_cr3();
    __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
}

static uint64_t *pt_for(uint64_t va, bool create) {
    uint64_t *pml4 = (uint64_t *)(arch_read_cr3() & ~0xFFFULL);
    size_t i4 = (va >> 39) & 0x1FF;

    if (!(pml4[i4] & 1)) {
        if (!create) return NULL;
        uint64_t *t = page_alloc();
        if (!t) return NULL;
        pml4[i4] = (uint64_t)t | 0x7;
        user_flush_tlb();
    }
    uint64_t *pdpt = (uint64_t *)(pml4[i4] & ~0xFFFULL);
    size_t i3 = (va >> 30) & 0x1FF;
    if (!(pdpt[i3] & 1)) {
        if (!create) return NULL;
        uint64_t *t = page_alloc();
        if (!t) return NULL;
        pdpt[i3] = (uint64_t)t | 0x7;
        user_flush_tlb();
    }
    uint64_t *pd = (uint64_t *)(pdpt[i3] & ~0xFFFULL);
    size_t i2 = (va >> 21) & 0x1FF;
    if (pd[i2] & 0x80) return NULL; /* 2 MiB page: not user territory */
    if (!(pd[i2] & 1)) {
        if (!create) return NULL;
        uint64_t *t = page_alloc();
        if (!t) return NULL;
        pd[i2] = (uint64_t)t | 0x7;
        user_flush_tlb();
    }
    return (uint64_t *)(pd[i2] & ~0xFFFULL);
}

static uint64_t *pte_for(uint64_t va, bool create) {
    uint64_t *pt = pt_for(va, create);
    if (!pt) return NULL;
    return &pt[(va >> 12) & 0x1FF];
}

int user_ensure(uint64_t va, size_t len, uint64_t flags) {
    if (!len) return 0;
    uint64_t start = ALIGN_DOWN(va, PAGE_SIZE);
    uint64_t end = ALIGN_UP(va + len, PAGE_SIZE);
    if (end <= start || start < USER_BASE || end > USER_LIMIT) return -EINVAL;

    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
        uint64_t *pte = pte_for(p, true);
        if (!pte) return -ENOMEM;
        if (*pte & 1) {
            uint64_t nf = *pte & ~(0x2ULL | (1ULL << 63));
            if (flags & UPROT_WRITE) nf |= 0x2;
            if (!(flags & UPROT_EXEC)) nf |= (1ULL << 63);
            nf |= 0x4;
            *pte = nf;
            continue;
        }
        if (num_umaps >= MAX_UMAPS) return -ENOMEM;
        void *pa = page_alloc();
        if (!pa) return -ENOMEM;
        uint64_t f = 0x1 | 0x4;
        if (flags & UPROT_WRITE) f |= 0x2;
        if (!(flags & UPROT_EXEC)) f |= (1ULL << 63);
        *pte = (uint64_t)pa | f;
        umaps[num_umaps].va = p;
        umaps[num_umaps].pa = (uint64_t)pa;
        num_umaps++;
    }
    user_flush_tlb();
    return 0;
}

int user_protect(uint64_t va, size_t len, uint64_t flags) {
    if (va < USER_BASE || va >= USER_LIMIT ||
        va + len < va || va + len > USER_LIMIT) return -EINVAL;
    uint64_t start = ALIGN_DOWN(va, PAGE_SIZE);
    uint64_t end = ALIGN_UP(va + len, PAGE_SIZE);
    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
        uint64_t *pte = pte_for(p, false);
        if (!pte || !(*pte & 1)) continue;
        uint64_t nf = *pte & ~(0x2ULL | (1ULL << 63));
        if (flags & UPROT_WRITE) nf |= 0x2;
        if (!(flags & UPROT_EXEC)) nf |= (1ULL << 63);
        *pte = nf;
    }
    user_flush_tlb();
    return 0;
}

bool user_range_ok(uint64_t va, size_t len) {
    if (va < USER_BASE || va >= USER_LIMIT) return false;
    if (va + len < va || va + len > USER_LIMIT) return false;
    if (!len) return true;
    uint64_t start = ALIGN_DOWN(va, PAGE_SIZE);
    uint64_t end = ALIGN_UP(va + len, PAGE_SIZE);
    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
        uint64_t *pte = pte_for(p, false);
        if (!pte || !(*pte & 1) || !(*pte & 0x4)) return false;
    }
    return true;
}

bool user_range_writable(uint64_t va, size_t len) {
    if (!user_range_ok(va, len)) return false;
    if (!len) return true;
    uint64_t start = ALIGN_DOWN(va, PAGE_SIZE);
    uint64_t end = ALIGN_UP(va + len, PAGE_SIZE);
    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
        uint64_t *pte = pte_for(p, false);
        if (!pte || !(*pte & 0x2)) return false;
    }
    return true;
}

int user_copy_to(uint64_t va, const void *src, size_t len) {
    if (!user_range_ok(va, len)) return -EFAULT;
    memcpy((void *)va, src, len);
    return 0;
}

int user_copy_from(void *dst, uint64_t va, size_t len) {
    if (!user_range_ok(va, len)) return -EFAULT;
    memcpy(dst, (const void *)va, len);
    return 0;
}

int user_zero(uint64_t va, size_t len) {
    if (!user_range_ok(va, len)) return -EFAULT;
    memset((void *)va, 0, len);
    return 0;
}

/* Release empty page tables so a finished process leaves no frames behind. */
static void user_release_tables(void) {
    uint64_t *pml4 = (uint64_t *)(arch_read_cr3() & PTE_ADDR_MASK);
    for (int i4 = 0; i4 < 512; i4++) {
        if (!(pml4[i4] & 1)) continue;
        uint64_t *pdpt = (uint64_t *)(pml4[i4] & PTE_ADDR_MASK);
        for (int i3 = 0; i3 < 512; i3++) {
            if (!(pdpt[i3] & 1)) continue;
            uint64_t *pd = (uint64_t *)(pdpt[i3] & PTE_ADDR_MASK);
            for (int i2 = 0; i2 < 512; i2++) {
                if (!(pd[i2] & 1) || (pd[i2] & 0x80)) continue; /* absent or 2 MiB */
                uint64_t *pt = (uint64_t *)(pd[i2] & PTE_ADDR_MASK);
                bool empty = true;
                for (int i1 = 0; i1 < 512; i1++) if (pt[i1] & 1) { empty = false; break; }
                if (empty) { page_free(pt); pd[i2] = 0; }
            }
            /* drop page-directory tables we allocated for the upper regions
             * (pdpt[0] and its PD are the bootstrap tables, never freed) */
            if (i3 >= 1) {
                bool empty = true;
                for (int i2 = 0; i2 < 512; i2++) if (pd[i2] & 1) { empty = false; break; }
                if (empty) { page_free(pd); pdpt[i3] = 0; }
            }
        }
    }
}

void user_reset(void) {
    for (int i = 0; i < num_umaps; i++) {
        uint64_t *pte = pte_for(umaps[i].va, false);
        /* compare only the physical address field: bit 63 is NX and the low
         * 12 bits are permission/status flags, none of them part of the frame */
        if (pte && (*pte & 1) && ((*pte & PTE_ADDR_MASK) == umaps[i].pa)) *pte = 0;
        page_free((void *)umaps[i].pa);
    }
    num_umaps = 0;
    user_release_tables();
    user_flush_tlb();
}

uint64_t user_setup_unix_stack(int argc, char **argv, uint64_t entry, const char *extra) {
    int rc = user_ensure(USER_STACK_TOP - 32 * PAGE_SIZE, 32 * PAGE_SIZE, UPROT_READ | UPROT_WRITE);
    if (rc < 0) return 0;

    uint64_t sp = USER_STACK_TOP - 16;
    uint64_t argp[32];
    int nargs = argc > 32 ? 32 : argc;
    for (int i = 0; i < nargs; i++) {
        size_t l = strlen(argv[i]) + 1;
        if (sp < USER_STACK_TOP - 32 * PAGE_SIZE + 512) return 0;
        sp -= l;
        if (user_copy_to(sp, argv[i], l) < 0) return 0;
        argp[i] = sp;
    }
    if (extra) {
        size_t l = strlen(extra) + 1;
        sp -= l;
        if (user_copy_to(sp, extra, l) < 0) return 0;
    }
    sp = ALIGN_DOWN(sp, 16);

    uint64_t words[128];
    int n = 0;
    words[n++] = (uint64_t)nargs;
    for (int i = 0; i < nargs; i++) words[n++] = argp[i];
    words[n++] = 0; /* argv NULL */
    words[n++] = 0; /* envp NULL */
    words[n++] = 6;  words[n++] = PAGE_SIZE; /* AT_PAGESZ */
    words[n++] = 9;  words[n++] = entry;     /* AT_ENTRY */
    words[n++] = 0;  words[n++] = 0;         /* AT_NULL */

    sp -= (uint64_t)n * sizeof(uint64_t);
    sp = ALIGN_DOWN(sp, 16);
    if (user_copy_to(sp, words, (size_t)n * sizeof(uint64_t)) < 0) return 0;
    return sp;
}

/* ------------------------------------------------------------ lifecycle */

static void syscall_setup(void) {
    wrmsr(0xC0000081, ((uint64_t)0x10 << 48) | ((uint64_t)0x08 << 32));
    wrmsr(0xC0000082, (uint64_t)syscall_entry);
    wrmsr(0xC0000084, 0x600); /* clear IF and DF on entry */
    uint64_t efer = rdmsr(0xC0000080);
    wrmsr(0xC0000080, efer | 1); /* SCE */
    wrmsr(0xC0000100, 0);        /* FS base */
    wrmsr(0xC0000101, 0);        /* GS base */
}

void proc_init(void) {
    syscall_setup();
    current_proc = NULL;
    num_umaps = 0;
}

/* Restart path for the "personas" section: drop any user mappings and the
 * process slot.  Only valid when no foreign process is on the CPU, which is
 * the case for every shell/desktop command. */
void proc_reset(void) {
    current_proc = NULL;
    user_reset();
    num_umaps = 0;
    next_pid = 100;
}

int proc_run(fs_node *file, int argc, char **argv, fs_node *cwd,
             stream_t *in, stream_t *out, stream_t *err, const char *cmdline) {
    ident_t id;
    char errbuf[192];
    int rc;

    if (!file || file->type != FS_FILE) return -ENOENT;
    identify_file(file, &id);

    memset(&proc_slot, 0, sizeof proc_slot);
    proc_slot.pid = next_pid++;
    proc_slot.in = in ? in : stream_null();
    proc_slot.out = out ? out : stream_console();
    proc_slot.err = err ? err : stream_console();
    proc_slot.cwd = cwd ? cwd : fs_root();
    proc_slot.persona = PERSONA_LINUX;
    proc_slot.argc = argc;
    proc_slot.argv = argv;
    strncpy(proc_slot.name, file->name, sizeof proc_slot.name - 1);

    if (cmdline && *cmdline) {
        strncpy(proc_slot.cmdline, cmdline, sizeof proc_slot.cmdline - 1);
    } else {
        size_t used = 0;
        for (int i = 0; i < argc && used < sizeof proc_slot.cmdline - 1; i++) {
            int wrote = ksnprintf(proc_slot.cmdline + used, sizeof proc_slot.cmdline - used,
                                  "%s%s", i ? " " : "", argv[i]);
            if (wrote > 0) used += (size_t)wrote;
        }
    }

    errbuf[0] = 0;
    switch (id.format) {
    case FMT_ELF:
        proc_slot.persona = PERSONA_LINUX;
        rc = elf_load(file, &proc_slot, errbuf, sizeof errbuf);
        break;
    case FMT_PE:
        proc_slot.persona = PERSONA_WINDOWS;
        rc = pe_load(file, &proc_slot, errbuf, sizeof errbuf);
        break;
    case FMT_MACHO:
        proc_slot.persona = PERSONA_DARWIN;
        rc = macho_load(file, &proc_slot, errbuf, sizeof errbuf);
        break;
    case FMT_APK:
    case FMT_DEX:
        proc_slot.persona = PERSONA_ANDROID;
        rc = android_run(file, &proc_slot, errbuf, sizeof errbuf);
        break;
    default:
        rc = -ENOEXEC_UNKNOWN;
        ksnprintf(errbuf, sizeof errbuf,
                  "%s: no runner for %s (%s)", file->name, id.name, id.platform);
        break;
    }

    if (rc < 0) {
        user_reset();
        if (errbuf[0]) stream_printf(proc_slot.err, "  %s\n", errbuf);
        return rc;
    }
    if (proc_slot.completed) {
        int code = proc_slot.exit_code;
        user_reset();
        return code;
    }
    if (!proc_slot.entry) {
        user_reset();
        stream_printf(proc_slot.err, "  %s: loader produced no entry point\n", file->name);
        return -EINVAL;
    }

    current_proc = &proc_slot;
    proc_slot.start_cycles = cpu_rdtsc();
    arch_set_kernel_stack((uint64_t)user_kernel_stack + sizeof user_kernel_stack);
    input_clear_ctrl_c();

    if (cpu_saveland(&kernel_return) != 0) {
        user_reset();
        int code = proc_slot.exit_code;
        current_proc = NULL;
        return code;
    }

    arch_enter_user(proc_slot.entry, proc_slot.user_rsp,
                    (uint64_t)user_kernel_stack + sizeof user_kernel_stack);
}

void proc_exit(int code) {
    if (current_proc) {
        current_proc->exit_code = code;
        current_proc->exited = true;
    }
    cpu_sti();
    cpu_longland(&kernel_return);
}

void proc_user_fault(regs_t *r) {
    if (!current_proc) kpanic("user fault with no current process");

    uint64_t cr2 = 0;
    if (r->vector == 14) __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    const char *why = r->vector == 14 ? "segmentation fault" :
                      r->vector == 13 ? "general protection fault" :
                      r->vector == 6  ? "invalid opcode" :
                      r->vector == 0  ? "divide by zero" :
                      r->vector == 3  ? "breakpoint" : "cpu exception";

    kprintf("\n  \033[1;31m[%s]\033[0m pid %d (%s) killed: %s at rip=%016lx%s\n",
            persona_name(current_proc->persona), current_proc->pid, current_proc->name,
            why, r->rip, r->vector == 14 ? " (bad user access)" : "");
    if (r->vector == 14) kprintf("          faulting address: %016lx\n", cr2);

    /* map the x86 exception to the Unix signal convention used by the shell */
    int sig = 139;                        /* SIGSEGV */
    switch (r->vector) {
    case 0: case 16: case 19: sig = 136; break;  /* SIGFPE  */
    case 3: sig = 131; break;                    /* SIGTRAP */
    case 4: case 6: sig = 132; break;            /* SIGILL  */
    case 13: case 14: case 17: sig = 139; break; /* SIGSEGV */
    default: sig = 139; break;
    }
    current_proc->exit_code = sig;
    current_proc->exited = true;
    cpu_sti();
    cpu_longland(&kernel_return);
}

void proc_user_kill(regs_t *r) {
    (void)r;
    if (!current_proc) cpu_longland(&kernel_return);
    kprintf("\n  ^C  pid %d (%s) interrupted\n", current_proc->pid, current_proc->name);
    current_proc->exit_code = 130;
    current_proc->exited = true;
    input_clear_ctrl_c();
    cpu_sti();
    cpu_longland(&kernel_return);
}

/* ------------------------------------------------------------- syscalls */

typedef struct {
    uint64_t r15, r14, r13, r12, rbp, rbx, r10, r9, r8, rdx, rsi, rdi, rflags, rip, nr;
} scframe_t;

void syscall_dispatch_frame(scframe_t *f, uint64_t user_rsp) {
    (void)user_rsp;
    long ret = syscall_exec(f->nr, f->rdi, f->rsi, f->rdx, f->r10, f->r8, f->r9);
    f->nr = (uint64_t)ret;
}

long syscall_exec(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                  uint64_t a3, uint64_t a4, uint64_t a5) {
    if (!current_proc) return -ENOSYS;
    switch (current_proc->persona) {
    case PERSONA_LINUX:
        return linux_syscall(nr, a0, a1, a2, a3, a4, a5);
    case PERSONA_DARWIN:
        return darwin_syscall(nr, a0, a1, a2, a3, a4, a5);
    case PERSONA_WINDOWS:
        return win32_syscall(nr & 0xFFFF, a0, a1, a2, a3, a4, a5);
    default:
        return -ENOSYS;
    }
}
