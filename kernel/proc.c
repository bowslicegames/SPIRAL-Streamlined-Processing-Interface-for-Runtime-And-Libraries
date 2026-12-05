/* Spiral - processes, ring-3 entry, user address space, syscall frame */
#include "proc.h"
#include "compat.h"
#include "net.h"

extern int  cpu_saveland(kernel_ctx_t *ctx);
extern void cpu_longland(kernel_ctx_t *ctx) __attribute__((noreturn));
extern void syscall_entry(void);

proc_t *current_proc;

static kernel_ctx_t kernel_return;
static proc_t proc_table[MAX_PROCS];
static proc_t *proc_main;
static int proc_main_code;
static int next_pid = 100;
uint64_t syscall_saved_rip, syscall_saved_rsp;
uint64_t syscall_saved_rbx, syscall_saved_rbp;
uint64_t syscall_saved_r12, syscall_saved_r13, syscall_saved_r14, syscall_saved_r15;
uint64_t syscall_saved_rdi, syscall_saved_rsi, syscall_saved_rdx;
uint64_t syscall_saved_r8, syscall_saved_r9, syscall_saved_r10;
/* Set on every process activation; isr.S uses these to give each process its
 * own syscall stack and saved user RSP slot. */
uint64_t syscall_stack_ptr;
uint64_t syscall_user_rsp_slot;

static void user_space_destroy(addrspace_t *as);
static void user_space_activate(addrspace_t *as);
static void proc_close_sockets(proc_t *p);
static void proc_free_slot(proc_t *p);

static uint64_t kstack_checks;

/* Set by proc_execve() and consumed by syscall_dispatch_frame(): the syscall
 * return frame must point at the new image, not at the instruction after the
 * execve call in the image that no longer exists. */
static bool exec_pending;
static uint64_t exec_entry;

/* Verify the guard word under a live process's kernel stack.  The compiler
 * canary protects individual frames; this catches a frame or call chain that
 * ran off the bottom of the 16 KiB stack entirely. */
static void proc_check_kstack(proc_t *p) {
    if (!p || p->state == PROC_FREE) return;
    if (p->kstack_guard != (PROC_KSTACK_GUARD ^ (uint64_t)(uint32_t)p->pid))
        kpanic("process %d (%s): kernel stack overflowed its bottom guard",
               p->pid, p->name[0] ? p->name : "unnamed");
    kstack_checks++;
}

uint64_t proc_stack_guard_checks(void) { return kstack_checks; }

typedef struct { uint64_t va, pa; } umap_t;
#define MAX_UMAPS 1024

/* physical address field of a page-table entry (bits 12..51) */
#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL

/* A live virtual address space.  The kernel identity window and the device
 * windows are shared supervisor-only entries; all user mappings live in
 * private PDPTs/PDs/PTs under PML4[0].  Having the tree and its mapping list
 * in one object is what lets several address spaces coexist and be switched
 * by the scheduler. */
typedef struct addrspace {
    uint64_t *pml4;
    int nmaps;
    umap_t maps[MAX_UMAPS];
} addrspace_t;

static addrspace_t *current_as;
static uint64_t *kernel_pml4;
static uint64_t *kernel_pd;
static uint64_t kernel_cr3;
/* PD entries 0..511 of the low 1 GiB that the kernel itself owns: the 2 MiB
 * identity pages and, since W^X, the 4 KiB page tables that split the kernel
 * image.  User mappings must never allocate a page table there, and process
 * teardown must never free the kernel's tables. */
static bool kernel_pd_owned[512];

/* ------------------------------------------------------- page table walk */

void user_flush_tlb(void) {
    uint64_t cr3 = arch_read_cr3();
    __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
}

static uint64_t *pt_for(uint64_t va, bool create) {
    if (!current_as) return NULL;
    uint64_t *pml4 = current_as->pml4;
    size_t i4 = (va >> 39) & 0x1FF;
    if (i4 != 0) return NULL; /* user addresses live below 512 GiB */

    if (!(pml4[0] & 1)) return NULL;
    uint64_t *pdpt = (uint64_t *)(pml4[0] & PTE_ADDR_MASK);
    size_t i3 = (va >> 30) & 0x1FF;
    if (i3 > 1) return NULL; /* USER_LIMIT is 2 GiB */
    if (!(pdpt[i3] & 1)) {
        if (!create) return NULL;
        uint64_t *t = page_alloc();
        if (!t) return NULL;
        pdpt[i3] = (uint64_t)t | 0x7;
    }
    uint64_t *pd = (uint64_t *)(pdpt[i3] & PTE_ADDR_MASK);
    size_t i2 = (va >> 21) & 0x1FF;
    if (pd[i2] & 0x80) return NULL; /* 2 MiB page: not user territory */
    /* A kernel-owned 4 KiB page table (the W^X split image) is not user
     * territory either: writing its entries would unmap the kernel. */
    if (i3 == 0 && kernel_pd_owned[i2]) return NULL;
    if (!(pd[i2] & 1)) {
        if (!create) return NULL;
        uint64_t *t = page_alloc();
        if (!t) return NULL;
        pd[i2] = (uint64_t)t | 0x7;
    }
    return (uint64_t *)(pd[i2] & PTE_ADDR_MASK);
}

static uint64_t *pte_for(uint64_t va, bool create) {
    uint64_t *pt = pt_for(va, create);
    if (!pt) return NULL;
    return &pt[(va >> 12) & 0x1FF];
}

int user_ensure(uint64_t va, size_t len, uint64_t flags) {
    if (!len) return 0;
    if (!current_as) return -ENOMEM;
    uint64_t start = ALIGN_DOWN(va, PAGE_SIZE);
    uint64_t end = ALIGN_UP(va + len, PAGE_SIZE);
    if (end <= start || start < USER_BASE || end > USER_LIMIT) return -EINVAL;
    /* One unmapped page below the initial stack is a permanent guard. */
    uint64_t guard = USER_STACK_TOP - 33 * PAGE_SIZE;
    if (start <= guard && end > guard) return -EINVAL;
    /* W^X: a mapping is never writable and executable at the same time. */
    if ((flags & UPROT_EXEC) && (flags & UPROT_WRITE)) flags &= ~UPROT_WRITE;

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
        if (current_as->nmaps >= MAX_UMAPS) return -ENOMEM;
        void *pa = page_alloc();
        if (!pa) return -ENOMEM;
        uint64_t f = 0x1 | 0x4;
        if (flags & UPROT_WRITE) f |= 0x2;
        if (!(flags & UPROT_EXEC)) f |= (1ULL << 63);
        *pte = (uint64_t)pa | f;
        current_as->maps[current_as->nmaps].va = p;
        current_as->maps[current_as->nmaps].pa = (uint64_t)pa;
        current_as->nmaps++;
    }
    user_flush_tlb();
    return 0;
}

int user_protect(uint64_t va, size_t len, uint64_t flags) {
    if (!current_as) return -ENOMEM;
    if (va < USER_BASE || va >= USER_LIMIT ||
        va + len < va || va + len > USER_LIMIT) return -EINVAL;
    if ((flags & UPROT_EXEC) && (flags & UPROT_WRITE)) flags &= ~UPROT_WRITE;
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

/* munmap: drop the PTEs and give the frames back.  Tables stay allocated for
 * the process lifetime, so a later mmap at the same address reuses them. */
int user_unmap(uint64_t va, size_t len) {
    if (!current_as) return -ENOMEM;
    if (!len) return 0;
    if (va + len < va) return -EINVAL;
    uint64_t start = ALIGN_DOWN(va, PAGE_SIZE);
    uint64_t end = ALIGN_UP(va + len, PAGE_SIZE);
    if (start < USER_BASE || end > USER_LIMIT) return -EINVAL;

    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
        uint64_t *pte = pte_for(p, false);
        if (!pte || !(*pte & 1)) continue;
        uint64_t pa = *pte & PTE_ADDR_MASK;
        *pte = 0;
        for (int i = 0; i < current_as->nmaps; i++) {
            if (current_as->maps[i].va != p || current_as->maps[i].pa != pa) continue;
            current_as->maps[i] = current_as->maps[current_as->nmaps - 1];
            current_as->nmaps--;
            page_free((void *)(uintptr_t)pa);
            break;
        }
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
    if (!user_range_writable(va, len)) return -EFAULT;
    memcpy((void *)va, src, len);
    return 0;
}

int user_copy_from(void *dst, uint64_t va, size_t len) {
    if (!user_range_ok(va, len)) return -EFAULT;
    memcpy(dst, (const void *)va, len);
    return 0;
}

/* Loader-only writes into an image that is not user-writable (for example an
 * R-X text segment).  Syscalls must use user_copy_to, which enforces W. */
int user_image_write(uint64_t va, const void *src, size_t len) {
    if (!user_range_ok(va, len)) return -EFAULT;
    memcpy((void *)va, src, len);
    return 0;
}

int user_image_zero(uint64_t va, size_t len) {
    if (!user_range_ok(va, len)) return -EFAULT;
    memset((void *)va, 0, len);
    return 0;
}

/* Allocate a fresh address space.  The kernel's identity window and the
 * supervisor-only device windows are copied into the new PML4; no user
 * mapping is inherited from any earlier process. */
static addrspace_t *user_space_create(void) {
    if (!kernel_pml4 || !kernel_pd) return NULL;

    addrspace_t *as = kmalloc(sizeof *as);
    uint64_t *pml4 = page_alloc();
    uint64_t *pdpt = page_alloc();
    uint64_t *pd0 = page_alloc();
    uint64_t *pd1 = page_alloc();
    if (!as || !pml4 || !pdpt || !pd0 || !pd1) {
        if (as) kfree(as);
        if (pml4) page_free(pml4);
        if (pdpt) page_free(pdpt);
        if (pd0) page_free(pd0);
        if (pd1) page_free(pd1);
        return NULL;
    }
    memset(as, 0, sizeof *as);
    memset(pml4, 0, PAGE_SIZE);
    memset(pdpt, 0, PAGE_SIZE);
    memset(pd0, 0, PAGE_SIZE);
    memset(pd1, 0, PAGE_SIZE);

    /* Kernel mappings: low VGA/RAM and 16..64 MiB, plus every device window
     * that gfx/net installed in the bootstrap tree.  These entries are
     * supervisor-only, so ring 3 cannot read or write them. */
    for (int i = 1; i < 512; i++) pml4[i] = kernel_pml4[i];
    for (int i = 0; i < 512; i++) pd0[i] = kernel_pd[i];

    pml4[0] = (uint64_t)pdpt | 0x7;
    pdpt[0] = (uint64_t)pd0 | 0x7;
    pdpt[1] = (uint64_t)pd1 | 0x7;

    as->pml4 = pml4;
    return as;
}

/* Copy every user mapping into a new private address space.  The source is
 * active when fork calls this; each page is staged through one kernel frame so
 * the destination can be filled while it owns CR3. */
static addrspace_t *user_space_clone(addrspace_t *src) {
    if (!src) return NULL;
    addrspace_t *dst = user_space_create();
    if (!dst) return NULL;
    void *tmp = page_alloc();
    if (!tmp) { user_space_destroy(dst); return NULL; }
    bool ok = true;
    for (int i = 0; i < src->nmaps && ok; i++) {
        uint64_t va = src->maps[i].va;
        uint64_t *pte = pte_for(va, false);
        if (!pte || !(*pte & 1)) { ok = false; break; }
        memcpy(tmp, (const void *)va, PAGE_SIZE);
        uint64_t flags = UPROT_READ;
        if (*pte & 0x2) flags |= UPROT_WRITE;
        if (!(*pte & (1ULL << 63))) flags |= UPROT_EXEC;
        user_space_activate(dst);
        /* Fill the private copy writable and non-executable, then apply
         * the source's final protection.  Writing straight into an R-X
         * text page would fault once CR0.WP is set. */
        uint64_t load = (flags | UPROT_WRITE) & ~UPROT_EXEC;
        if (user_ensure(va, PAGE_SIZE, load) < 0) ok = false;
        else memcpy((void *)va, tmp, PAGE_SIZE);
        if (ok && user_protect(va, PAGE_SIZE, flags) < 0) ok = false;
        user_space_activate(src);
    }
    page_free(tmp);
    user_space_activate(src);
    if (!ok) { user_space_destroy(dst); return NULL; }
    return dst;
}

static void user_space_activate(addrspace_t *as) {
    if (!as) return;
    current_as = as;
    arch_write_cr3((uint64_t)as->pml4);
}

/* Release the private page tables.  Shared kernel/device tables are never
 * touched: only PML4[0] and the two user PDPTs belong to the process. */
static void user_release_tables(addrspace_t *as) {
    uint64_t *pml4 = as->pml4;
    uint64_t *pdpt = (uint64_t *)(pml4[0] & PTE_ADDR_MASK);
    if (pdpt) {
        for (int i3 = 0; i3 < 2; i3++) {
            if (!(pdpt[i3] & 1)) continue;
            uint64_t *pd = (uint64_t *)(pdpt[i3] & PTE_ADDR_MASK);
            for (int i2 = 0; i2 < 512; i2++) {
                if (!(pd[i2] & 1) || (pd[i2] & 0x80)) continue;
                if (i3 == 0 && kernel_pd_owned[i2]) continue;  /* kernel table */
                page_free((void *)(pd[i2] & PTE_ADDR_MASK));
                pd[i2] = 0;
            }
            page_free(pd);
            pdpt[i3] = 0;
        }
        page_free(pdpt);
    }
    page_free(pml4);
    as->pml4 = NULL;
}

/* Destroy a space even if it is not the active one.  The active tree is left
 * before its frames are freed, so the kernel never executes on freed tables. */
static void user_space_destroy(addrspace_t *as) {
    if (!as) return;
    bool active = current_as == as;
    if (active) arch_write_cr3(kernel_cr3);
    for (int i = 0; i < as->nmaps; i++) {
        if (active) {
            uint64_t *pte = pte_for(as->maps[i].va, false);
            if (pte && (*pte & 1) && ((*pte & PTE_ADDR_MASK) == as->maps[i].pa)) *pte = 0;
        }
        page_free((void *)as->maps[i].pa);
    }
    as->nmaps = 0;
    user_release_tables(as);
    if (active) current_as = NULL;
    kfree(as);
}

void user_reset(void) {
    if (!current_as) {
        if (kernel_cr3) arch_write_cr3(kernel_cr3);
        return;
    }
    user_space_destroy(current_as);
}

#ifdef SPIRAL_SELFTEST
/* munmap must drop the mapping and return its frames, and the address space
 * teardown must still balance afterwards. */
bool user_unmap_selftest(void) {
    user_reset();
    uint64_t before = 0, after = 0;
    page_stats(&before, NULL);
    addrspace_t *a = user_space_create();
    if (!a) return false;
    user_space_activate(a);
    bool ok = user_ensure(0x60000000ULL, 8 * PAGE_SIZE, UPROT_READ | UPROT_WRITE) == 0;
    ok = ok && user_range_ok(0x60000000ULL, 8 * PAGE_SIZE);
    ok = ok && user_range_writable(0x60000000ULL, 8 * PAGE_SIZE);
    ok = ok && user_unmap(0x60000000ULL, 8 * PAGE_SIZE) == 0;
    ok = ok && !user_range_ok(0x60000000ULL, 8 * PAGE_SIZE);
    user_space_destroy(a);
    page_stats(&after, NULL);
    user_reset();
    return ok && after == before;
}

bool user_space_selftest(void) {
    user_reset();
    uint64_t base_cr3 = kernel_cr3;
    uint64_t frames_before = 0, frames_after = 0;
    page_stats(&frames_before, NULL);
    bool ok = false;
    const uint64_t va = 0x50000000ULL;
    uint64_t value_a = 0x1122334455667788ULL, value_b = 0x8877665544332211ULL;

    addrspace_t *a = user_space_create();
    if (!a) return false;
    user_space_activate(a);
    bool switched_a = arch_read_cr3() == (uint64_t)a->pml4;
    bool mapped_a = user_ensure(va, PAGE_SIZE, UPROT_READ | UPROT_WRITE) == 0;
    uint64_t *pte = pte_for(va, false);
    bool user_bit = pte && (*pte & 0x4);
    bool no_exec = pte && (*pte & (1ULL << 63));
    bool wrote_a = user_copy_to(va, &value_a, sizeof value_a) == 0;

    bool wx = user_ensure(va + PAGE_SIZE, PAGE_SIZE,
                          UPROT_READ | UPROT_WRITE | UPROT_EXEC) == 0;
    uint64_t *wpte = pte_for(va + PAGE_SIZE, false);
    wx = wx && wpte && !(*wpte & 0x2) && !(*wpte & (1ULL << 63));
    bool guard = user_ensure(USER_STACK_TOP - 33 * PAGE_SIZE, PAGE_SIZE,
                             UPROT_READ | UPROT_WRITE) < 0;

    addrspace_t *b = user_space_create();
    if (!b) { user_space_destroy(a); return false; }
    user_space_activate(b);
    bool switched_b = arch_read_cr3() == (uint64_t)b->pml4;
    bool fresh = !user_range_ok(va, PAGE_SIZE);
    bool mapped_b = user_ensure(va, PAGE_SIZE, UPROT_READ | UPROT_WRITE) == 0;
    uint64_t back = 0;
    bool zero_b = user_copy_from(&back, va, sizeof back) == 0 && back == 0;
    bool wrote_b = user_copy_to(va, &value_b, sizeof value_b) == 0;

    user_space_activate(a);
    bool read_a = user_copy_from(&back, va, sizeof back) == 0 && back == value_a;
    user_space_activate(b);
    bool read_b = user_copy_from(&back, va, sizeof back) == 0 && back == value_b;

    user_space_destroy(a);
    user_space_destroy(b);
    bool restored = arch_read_cr3() == base_cr3;
    page_stats(&frames_after, NULL);
    bool no_leak = frames_after == frames_before;

    ok = switched_a && switched_b && mapped_a && mapped_b && user_bit && no_exec &&
         wrote_a && zero_b && wrote_b && read_a && read_b && wx && guard &&
         restored && fresh && no_leak;
    user_reset();
    return ok;
}
#endif

uint64_t user_setup_unix_stack(int argc, char **argv, uint64_t entry, const char *extra) {
    int rc = user_ensure(USER_STACK_TOP - 32 * PAGE_SIZE, 32 * PAGE_SIZE, UPROT_READ | UPROT_WRITE);
    if (rc < 0) return 0;

    /* Never hand a process a stack whose guard page is mapped by a segment. */
    if (user_range_ok(USER_STACK_TOP - 33 * PAGE_SIZE, PAGE_SIZE)) return 0;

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
    /* SYSRET computes CS = STAR[63:48] + 16 and SS = STAR[63:48] + 8.
     * On AMD the SS result keeps its RPL (0x18 for a 0x10 base), so the
     * base must be 0x13: 0x13 + 16 = 0x23 (user code) and 0x13 + 8 =
     * 0x1b (user data), with RPL 3 on both CPUs.  SYSCALL uses
     * STAR[47:32] = 0x08 and gets SS = 0x10 (kernel data). */
    wrmsr(0xC0000081, ((uint64_t)0x13 << 48) | ((uint64_t)0x08 << 32));
    wrmsr(0xC0000082, (uint64_t)syscall_entry);
    wrmsr(0xC0000084, 0x600); /* clear IF and DF on entry */
    uint64_t efer = rdmsr(0xC0000080);
    wrmsr(0xC0000080, efer | 1); /* SCE */
    wrmsr(0xC0000100, 0);        /* FS base */
    wrmsr(0xC0000101, 0);        /* GS base */
}

void proc_init(void) {
    syscall_setup();
    memset(proc_table, 0, sizeof proc_table);
    for (int i = 0; i < MAX_PROCS; i++)
        for (int fd = 0; fd < 16; fd++) proc_table[i].fd_sock[fd] = -1;
    current_proc = NULL;
    current_as = NULL;
    proc_main = NULL;
    proc_main_code = 0;
    next_pid = 100;
    kernel_cr3 = arch_read_cr3();
    kernel_pml4 = (uint64_t *)(kernel_cr3 & PTE_ADDR_MASK);
    uint64_t *kernel_pdpt = (uint64_t *)(kernel_pml4[0] & PTE_ADDR_MASK);
    kernel_pd = (uint64_t *)(kernel_pdpt[0] & PTE_ADDR_MASK);
    for (int i = 0; i < 512; i++)
        kernel_pd_owned[i] = (kernel_pd[i] & 1) != 0;
}

/* Restart path for the "personas" section: drop every user address space
 * and reset the process table.  Only valid when the shell owns the CPU. */
void proc_reset(void) {
    current_proc = NULL;
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_close_sockets(&proc_table[i]);
        if (proc_table[i].as) {
            user_space_destroy(proc_table[i].as);
            proc_table[i].as = NULL;
        }
    }
    current_as = NULL;
    if (kernel_cr3) arch_write_cr3(kernel_cr3);
    memset(proc_table, 0, sizeof proc_table);
    for (int i = 0; i < MAX_PROCS; i++)
        for (int fd = 0; fd < 16; fd++) proc_table[i].fd_sock[fd] = -1;
    proc_main = NULL;
    proc_main_code = 0;
    next_pid = 100;
}

int proc_list(proc_info_t *out, int max) {
    int n = 0;
    for (int i = 0; i < MAX_PROCS && n < max; i++) {
        proc_t *p = &proc_table[i];
        if (p->state == PROC_FREE) continue;
        out[n].pid = p->pid;
        out[n].persona = p->persona;
        out[n].state = p->state;
        out[n].current = p == current_proc;
        strncpy(out[n].name, p->name, sizeof out[n].name - 1);
        out[n].name[sizeof out[n].name - 1] = 0;
        n++;
    }
    return n;
}

static proc_t *proc_alloc(void) {
    for (int i = 0; i < MAX_PROCS; i++) {
        if (proc_table[i].state != PROC_FREE) continue;
        memset(&proc_table[i], 0, sizeof proc_table[i]);
        for (int fd = 0; fd < 16; fd++) proc_table[i].fd_sock[fd] = -1;
        proc_table[i].fpu[0] = 0x7F;  /* x87 control word 0x037F */
        proc_table[i].fpu[1] = 0x03;
        proc_table[i].fpu[24] = 0x80; /* MXCSR 0x1F80 */
        proc_table[i].fpu[25] = 0x1F;
        proc_table[i].pid = next_pid++;
        proc_table[i].kstack_guard =
            PROC_KSTACK_GUARD ^ (uint64_t)(uint32_t)proc_table[i].pid;
        proc_table[i].state = PROC_READY;
        return &proc_table[i];
    }
    return NULL;
}

/* Effective priority: the nice value improved by one level per 64 ticks a
 * process has been ready without running, capped at 40 levels.  Without the
 * aging term a busy high-priority process would starve every lower one. */
static int proc_effective_priority(const proc_t *p) {
    int aging = (int)(p->wait_ticks / 64);
    if (aging > 40) aging = 40;
    int eff = p->nice - aging;
    if (eff < -20) eff = -20;
    if (eff > 19) eff = 19;
    return eff;
}

/* Highest priority first, round-robin among equals: the scan starts after the
 * current process, so equal-priority processes take turns. */
static proc_t *proc_next_ready(void) {
    int start = current_proc ? (int)(current_proc - proc_table) : -1;
    proc_t *best = NULL;
    int best_eff = 0;
    for (int n = 1; n <= MAX_PROCS; n++) {
        proc_t *p = &proc_table[(start + n + MAX_PROCS) % MAX_PROCS];
        if (p->state != PROC_READY) continue;
        int eff = proc_effective_priority(p);
        if (!best || eff < best_eff) { best = p; best_eff = eff; }
    }
    return best;
}

static void proc_close_sockets(proc_t *p) {
    if (!p) return;
    for (int fd = 0; fd < 16; fd++) {
        if (p->fd_sock[fd] >= 0) {
            net_close(p->fd_sock[fd]);
            p->fd_sock[fd] = -1;
        }
    }
}

static void proc_activate(proc_t *p) {
    proc_t *prev = current_proc;
    proc_check_kstack(p);
    p->wait_ticks = 0;      /* it is running now, so its aging credit is spent */
    if (prev && prev != p) arch_fpu_save(prev->fpu);
    current_proc = p;
    user_space_activate(p->as);
    arch_set_kernel_stack((uint64_t)p->kstack + sizeof p->kstack);
    syscall_stack_ptr = (uint64_t)p->kstack + sizeof p->kstack;
    syscall_user_rsp_slot = (uint64_t)&p->user_syscall_rsp;
    wrmsr(0xC0000100, p->fs_base);
    wrmsr(0xC0000101, p->gs_base);
    arch_fpu_restore(p->fpu);
}

static void proc_finish_current(int code) __attribute__((noreturn));
static void proc_finish_current(int code) {
    proc_t *p = current_proc;
    proc_check_kstack(p);
    if (p) {
        p->exit_code = code;
        p->exited = true;
        p->state = PROC_ZOMBIE;
        if (p == proc_main) proc_main_code = code;
        proc_close_sockets(p);
    }

    /* A parent blocked in wait4 gets its child's status.  Switch to the parent
     * before freeing the child's page tables, then resume the parent's kernel
     * continuation with the per-process syscall stack. */
    /* A live parent may still call wait4, so keep the zombie until it does.
     * A parent that exits first reaps its zombie children here. */
    if (p) {
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *q = &proc_table[i];
            if (q->parent == p && q->state == PROC_ZOMBIE) proc_free_slot(q);
        }
    }
    proc_t *parent = p ? p->parent : NULL;
    if (parent && parent->state == PROC_WAITING) {
        parent->state = PROC_RUNNING;
        proc_activate(parent);
        if (p->as) {
            user_space_destroy(p->as);
            p->as = NULL;
        }
        cpu_longland(&parent->wait_ctx);
    }

    proc_t *next = proc_next_ready();
    if (next) {
        next->state = PROC_RUNNING;
        proc_activate(next);
        if (p && p->as) {
            user_space_destroy(p->as);
            p->as = NULL;
        }
        bool keep = p && p->parent && p->parent->state != PROC_ZOMBIE &&
                    p->parent->state != PROC_FREE;
        if (p && p != proc_main && !keep) {
            /* Do not memset here: this function is executing on p's own
             * kernel stack, and wiping proc_t would wipe the stack beneath
             * it.  proc_alloc() clears the slot on reuse. */
            p->state = PROC_FREE;
            p->as = NULL;
            p->parent = NULL;
        }
        arch_resume(&next->tf);
    }
    current_proc = NULL;
    current_as = NULL;
    if (kernel_cr3) arch_write_cr3(kernel_cr3);
    cpu_sti();
    cpu_longland(&kernel_return);
}

/* Fork duplicates the current address space page by page and adds a second
 * runnable process.  The child resumes at the instruction after the syscall
 * with rax = 0; the parent returns the child's pid. */
int proc_fork(void) {
    proc_t *p = current_proc;
    if (!p) return -ENOMEM;
    proc_t *c = proc_alloc();
    if (!c) return -ENOMEM;
    c->as = user_space_clone(p->as);
    if (!c->as) {
        c->state = PROC_FREE;
        return -ENOMEM;
    }
    c->persona = p->persona;
    c->in = p->in;
    c->out = p->out;
    c->err = p->err;
    c->cwd = p->cwd;
    c->argc = p->argc;
    c->argv = p->argv;
    c->brk_start = p->brk_start;
    c->brk = p->brk;
    c->mmap_next = p->mmap_next;
    c->fs_base = p->fs_base;
    c->gs_base = p->gs_base;
    arch_fpu_save(p->fpu);
    memcpy(c->fpu, p->fpu, sizeof c->fpu);
    memcpy(c->fds, p->fds, sizeof c->fds);
    for (int fd = 0; fd < 16; fd++) c->fd_sock[fd] = -1;
    c->parent = p;
    strncpy(c->name, p->name, sizeof c->name - 1);
    strncpy(c->cmdline, p->cmdline, sizeof c->cmdline - 1);

    memset(&c->tf, 0, sizeof c->tf);
    c->tf.rip = syscall_saved_rip;
    c->tf.rsp = syscall_saved_rsp;
    c->tf.rflags = 0x202;
    c->tf.cs = 0x23;
    c->tf.ss = 0x1b;
    c->tf.rax = 0;                 /* fork returns 0 in the child */
    c->tf.rbx = syscall_saved_rbx;
    c->tf.rbp = syscall_saved_rbp;
    c->tf.r12 = syscall_saved_r12;
    c->tf.r13 = syscall_saved_r13;
    c->tf.r14 = syscall_saved_r14;
    c->tf.r15 = syscall_saved_r15;
    /* Syscall-clobbered registers are caller-saved, but the child resumes as
     * if fork() returned, so it must see the parent's other registers. */
    c->tf.rdi = syscall_saved_rdi;
    c->tf.rsi = syscall_saved_rsi;
    c->tf.rdx = syscall_saved_rdx;
    c->tf.r8 = syscall_saved_r8;
    c->tf.r9 = syscall_saved_r9;
    c->tf.r10 = syscall_saved_r10;
    return c->pid;
}

static void proc_free_slot(proc_t *p) {
    if (!p) return;
    proc_check_kstack(p);
    proc_close_sockets(p);
    /* The slot is about to lose the pointer, so the address space has to be
     * released here; otherwise every reaped child leaked its page tables and
     * data pages until the frame allocator was empty.  The running process's
     * own space is released by the exit path. */
    if (p->as && p != current_proc) {
        user_space_destroy(p->as);
        p->as = NULL;
    }
    memset(p, 0, sizeof *p);
    for (int fd = 0; fd < 16; fd++) p->fd_sock[fd] = -1;
    p->state = PROC_FREE;
}

/* wait4(pid, status): block until one matching child is a zombie, reap it and
 * return its pid.  The parent's kernel continuation is saved on its own
 * syscall stack, so the child can run and make syscalls without overwriting
 * the parent's frame. */
int proc_wait(int pid, int *status, bool nohang) {
    proc_t *p = current_proc;
    if (!p) return -ECHILD;
    if (pid == 0) pid = -1; /* one process group in this kernel */
    for (;;) {
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *q = &proc_table[i];
            if (q->parent != p || q->state != PROC_ZOMBIE) continue;
            if (pid != -1 && pid != q->pid) continue;
            int code = q->exit_code;
            int qpid = q->pid;
            proc_free_slot(q);
            if (status) *status = code;
            return qpid;
        }
        bool live = false;
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *q = &proc_table[i];
            if (q->parent == p && q->state != PROC_FREE && q->state != PROC_ZOMBIE)
                live = true;
        }
        if (!live) return -ECHILD;
        if (nohang) return 0;

        p->state = PROC_WAITING;
        if (cpu_saveland(&p->wait_ctx) != 0) {
            p->state = PROC_RUNNING;
            continue;
        }
        proc_t *next = proc_next_ready();
        if (!next) {
            p->state = PROC_RUNNING;
            return -ECHILD;
        }
        next->state = PROC_RUNNING;
        proc_activate(next);
        arch_resume(&next->tf);
    }
}

void proc_timer_tick(regs_t *r) {
    proc_t *p = current_proc;
    if (!p || p->state != PROC_RUNNING) return;
    /* Age every runnable process that did not get the CPU this tick. */
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *q = &proc_table[i];
        if (q->state == PROC_READY && q->wait_ticks < 1000000) q->wait_ticks++;
    }
    p->tf = *r;
    proc_t *next = proc_next_ready();
    if (!next) return;
    p->state = PROC_READY;
    next->state = PROC_RUNNING;
    proc_activate(next);
    *r = next->tf;
}

/* ------------------------------------------------------------ execve(2) */

/* Copy a NUL-terminated user string, validating every byte as it goes. */
static int exec_user_string(uint64_t ptr, char *dst, size_t cap) {
    if (!ptr || !cap) return -EFAULT;
    for (size_t i = 0; i + 1 < cap; i++) {
        if (!user_range_ok(ptr + i, 1)) return -EFAULT;
        char c = *(const volatile char *)(ptr + i);
        dst[i] = c;
        if (!c) return 0;
    }
    dst[cap - 1] = 0;
    return -ENAMETOOLONG;
}

/* Replace the current image in place.  The fresh address space is built while
 * the old one is still intact, so a failed load returns an error to the
 * caller with its registers, descriptor table, cwd and pid unchanged. */
long proc_execve(const char *path, uint64_t uargv, uint64_t uenvp) {
    proc_t *p = current_proc;
    if (!p) return -ENOSYS;
    if (!path || !*path) return -ENOENT;
    (void)uenvp;   /* environment variables are not part of the ABI yet */

    fs_node *file = fs_resolve(p->cwd, path);
    if (!file) return -ENOENT;
    if (file->type != FS_FILE) return -EISDIR;
    if (!fs_permitted(file, p->euid, p->egid, 1, p->euid == 0)) return -EACCES;
    if (file->size < 4 || !file->data || memcmp(file->data, "\177ELF", 4))
        return -8;   /* ENOEXEC: only ELF images have an in-place loader */

    /* Copy argv before touching the address space: the pointers belong to
     * the old image and must be read while it is still mapped. */
    char argbuf[8][128];
    char *kargv[9];
    int argc = 0;
    if (uargv) {
        for (int i = 0; i < 8; i++) {
            uint64_t slot = 0;
            uint64_t at = uargv + (uint64_t)i * sizeof(uint64_t);
            if (!user_range_ok(at, sizeof slot)) return -EFAULT;
            memcpy(&slot, (const void *)at, sizeof slot);
            if (!slot) break;
            int rc = exec_user_string(slot, argbuf[i], sizeof argbuf[i]);
            if (rc < 0) return rc;
            kargv[i] = argbuf[i];
            argc++;
        }
        kargv[argc] = NULL;
    }

    addrspace_t *old_as = p->as;
    addrspace_t *new_as = user_space_create();
    if (!new_as) return -ENOMEM;

    char old_name[sizeof p->name];
    memcpy(old_name, p->name, sizeof p->name);
    uint64_t old_entry = p->entry, old_rsp = p->user_rsp;
    uint64_t old_brk_start = p->brk_start, old_brk = p->brk;
    uint64_t old_mmap = p->mmap_next;
    uint64_t old_ibase = p->image_base, old_isize = p->image_size;
    int old_argc = p->argc;
    char **old_argv = p->argv;
    persona_t old_persona = p->persona;

    p->as = new_as;
    user_space_activate(new_as);
    p->argc = argc;
    p->argv = kargv;
    p->persona = PERSONA_LINUX;
    const char *base = strrchr(path, '/');
    strncpy(p->name, base ? base + 1 : path, sizeof p->name - 1);
    p->name[sizeof p->name - 1] = 0;

    char errbuf[128];
    int rc = elf_load(file, p, errbuf, sizeof errbuf);
    if (rc < 0) {
        user_space_activate(old_as);
        p->as = old_as;
        memcpy(p->name, old_name, sizeof p->name);
        p->entry = old_entry;
        p->user_rsp = old_rsp;
        p->brk_start = old_brk_start;
        p->brk = old_brk;
        p->mmap_next = old_mmap;
        p->image_base = old_ibase;
        p->image_size = old_isize;
        p->argc = old_argc;
        p->argv = old_argv;
        p->persona = old_persona;
        user_space_destroy(new_as);
        return rc;
    }

    /* Success: the old image is unreachable from here on. */
    user_space_destroy(old_as);
    p->fs_base = 0;
    p->gs_base = 0;
    wrmsr(0xC0000100, 0);
    wrmsr(0xC0000101, 0);
    p->user_syscall_rsp = p->user_rsp;
    p->start_cycles = cpu_rdtsc();

    /* kargv points into this frame, which is about to disappear.  Move the
     * strings into the process slot and point argv at that storage; fork()
     * and the shell read argv long after execve returns. */
    p->argc = argc;
    for (int i = 0; i < argc; i++) {
        strncpy(p->argstore[i], argbuf[i], sizeof p->argstore[i] - 1);
        p->argstore[i][sizeof p->argstore[i] - 1] = 0;
        p->argv_store[i] = p->argstore[i];
    }
    p->argv_store[argc] = NULL;
    p->argv = p->argv_store;
    p->cmdline[0] = 0;
    size_t used = 0;
    for (int i = 0; i < argc && used < sizeof p->cmdline - 1; i++) {
        int w = ksnprintf(p->cmdline + used, sizeof p->cmdline - used,
                          "%s%s", i ? " " : "", p->argv_store[i]);
        if (w > 0) used += (size_t)w;
    }

    exec_entry = p->entry;
    exec_pending = true;
    return 0;
}

/* ------------------------------------------------------- credentials */

int proc_setuid(uint32_t uid) {
    proc_t *p = current_proc;
    if (!p) return -ENOSYS;
    if (p->euid == 0) {
        p->uid = p->euid = uid;
        return 0;
    }
    if (uid == p->uid || uid == p->euid) {
        p->euid = uid;
        return 0;
    }
    return -1;   /* EPERM: an unprivileged process cannot gain another id */
}

int proc_setgid(uint32_t gid) {
    proc_t *p = current_proc;
    if (!p) return -ENOSYS;
    if (p->euid == 0) {
        p->gid = p->egid = gid;
        return 0;
    }
    if (gid == p->gid || gid == p->egid) {
        p->egid = gid;
        return 0;
    }
    return -1;
}

/* ------------------------------------------------------------ priority */

static proc_t *proc_by_pid(int pid) {
    if (pid == 0) return current_proc;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (proc_table[i].state != PROC_FREE && proc_table[i].pid == pid)
            return &proc_table[i];
    }
    return NULL;
}

int proc_set_nice(int which, int who, int nice) {
    if (which != 0) return -EINVAL;          /* only PRIO_PROCESS is modelled */
    proc_t *p = proc_by_pid(who);
    if (!p) return -3;                        /* ESRCH */
    /* Unprivileged callers may only lower their priority (raise nice). */
    if (current_proc && current_proc->euid != 0 && nice < p->nice) return -1;
    if (nice < -20) nice = -20;
    if (nice > 19) nice = 19;
    p->nice = nice;
    return 0;
}

int proc_get_nice(int which, int who) {
    if (which != 0) return -EINVAL;
    proc_t *p = proc_by_pid(who);
    if (!p) return -3;
    /* getpriority(2) returns 20 - nice so the Unix range is 1..40. */
    return 20 - p->nice;
}

int proc_run(fs_node *file, int argc, char **argv, fs_node *cwd,
             stream_t *in, stream_t *out, stream_t *err, const char *cmdline) {
    ident_t id;
    char errbuf[192];
    int rc;

    if (!file || file->type != FS_FILE) return -ENOENT;
    if (!fs_permitted(file, 0, 0, 1, true)) return -EACCES;
    identify_file(file, &id);
    proc_reset();

    proc_t *p = proc_alloc();
    if (!p) {
        stream_printf(err ? err : stream_console(), "  process table is full\n");
        return -ENOMEM;
    }
    p->as = user_space_create();
    if (!p->as) {
        p->state = PROC_FREE;
        stream_printf(err ? err : stream_console(), "  out of memory: no address space\n");
        return -ENOMEM;
    }
    user_space_activate(p->as);
    p->in = in ? in : stream_null();
    p->out = out ? out : stream_console();
    p->err = err ? err : stream_console();
    p->cwd = cwd ? cwd : fs_root();
    p->persona = PERSONA_LINUX;
    p->argc = argc;
    p->argv = argv;
    strncpy(p->name, file->name, sizeof p->name - 1);

    if (cmdline && *cmdline) {
        strncpy(p->cmdline, cmdline, sizeof p->cmdline - 1);
    } else {
        size_t used = 0;
        for (int i = 0; i < argc && used < sizeof p->cmdline - 1; i++) {
            int wrote = ksnprintf(p->cmdline + used, sizeof p->cmdline - used,
                                  "%s%s", i ? " " : "", argv[i]);
            if (wrote > 0) used += (size_t)wrote;
        }
    }

    errbuf[0] = 0;
    switch (id.format) {
    case FMT_ELF:
        p->persona = PERSONA_LINUX;
        rc = elf_load(file, p, errbuf, sizeof errbuf);
        break;
    case FMT_PE:
        p->persona = PERSONA_WINDOWS;
        rc = pe_load(file, p, errbuf, sizeof errbuf);
        break;
    case FMT_MACHO:
        p->persona = PERSONA_DARWIN;
        rc = macho_load(file, p, errbuf, sizeof errbuf);
        break;
    case FMT_APK:
    case FMT_DEX:
        p->persona = PERSONA_ANDROID;
        rc = android_run(file, p, errbuf, sizeof errbuf);
        break;
    default:
        rc = -ENOEXEC_UNKNOWN;
        ksnprintf(errbuf, sizeof errbuf,
                  "%s: no runner for %s (%s)", file->name, id.name, id.platform);
        break;
    }

    if (rc < 0) {
        if (errbuf[0]) stream_printf(p->err, "  %s\n", errbuf);
        proc_reset();
        return rc;
    }
    if (p->completed) {
        int code = p->exit_code;
        proc_reset();
        return code;
    }
    if (!p->entry) {
        stream_printf(p->err, "  %s: loader produced no entry point\n", file->name);
        proc_reset();
        return -EINVAL;
    }

    memset(&p->tf, 0, sizeof p->tf);
    p->tf.rip = p->entry;
    p->tf.rsp = p->user_rsp;
    p->tf.rflags = 0x202;
    p->tf.cs = 0x23;
    p->tf.ss = 0x1b;
    p->tf.rax = 0;
    p->start_cycles = cpu_rdtsc();
    p->state = PROC_RUNNING;
    proc_main = p;
    proc_main_code = 0;
    proc_activate(p);
    input_clear_ctrl_c();

    if (cpu_saveland(&kernel_return) != 0) {
        int code = proc_main_code;
        proc_reset();
        return code;
    }
    arch_resume(&p->tf);
}

void proc_exit(int code) {
    proc_finish_current(code);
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
    proc_finish_current(sig);
}

void proc_user_kill(regs_t *r) {
    (void)r;
    if (!current_proc) cpu_longland(&kernel_return);
    kprintf("\n  ^C  pid %d (%s) interrupted\n", current_proc->pid, current_proc->name);
    input_clear_ctrl_c();
    proc_finish_current(130);
}

/* ------------------------------------------------------------- syscalls */

typedef struct {
    uint64_t r15, r14, r13, r12, rbp, rbx, r10, r9, r8, rdx, rsi, rdi, rflags, rip, nr;
} scframe_t;

/* Turn the current syscall frame into a saved process frame and run another
 * process.  Used by sched_yield: the yielding process later resumes straight
 * into ring 3 with the syscall's return value in rax. */
static bool syscall_yield(scframe_t *f, uint64_t user_rsp) {
    proc_t *p = current_proc;
    proc_t *next = p ? proc_next_ready() : NULL;
    if (!p || !next) return false;

    regs_t tf;
    memset(&tf, 0, sizeof tf);
    tf.r15 = f->r15; tf.r14 = f->r14; tf.r13 = f->r13; tf.r12 = f->r12;
    tf.r11 = f->rflags; tf.r10 = f->r10; tf.r9 = f->r9; tf.r8 = f->r8;
    tf.rbp = f->rbp; tf.rdi = f->rdi; tf.rsi = f->rsi; tf.rdx = f->rdx;
    tf.rcx = f->rip; tf.rbx = f->rbx; tf.rax = f->nr;
    tf.rip = f->rip; tf.cs = 0x23; tf.rflags = f->rflags | 0x200;
    tf.rsp = user_rsp; tf.ss = 0x1b;

    p->tf = tf;
    p->state = PROC_READY;
    next->state = PROC_RUNNING;
    proc_activate(next);
    arch_resume(&next->tf);
}

void syscall_dispatch_frame(scframe_t *f, uint64_t user_rsp) {
    syscall_saved_rip = f->rip;
    syscall_saved_rsp = user_rsp;
    syscall_saved_rbx = f->rbx;
    syscall_saved_rbp = f->rbp;
    syscall_saved_r12 = f->r12;
    syscall_saved_r13 = f->r13;
    syscall_saved_r14 = f->r14;
    syscall_saved_r15 = f->r15;
    syscall_saved_rdi = f->rdi;
    syscall_saved_rsi = f->rsi;
    syscall_saved_rdx = f->rdx;
    syscall_saved_r8 = f->r8;
    syscall_saved_r9 = f->r9;
    syscall_saved_r10 = f->r10;

    long ret = syscall_exec(f->nr, f->rdi, f->rsi, f->rdx, f->r10, f->r8, f->r9);
    if (exec_pending) {
        /* The image was replaced: return to its entry point with a clean
         * register state and the stack proc_execve() built for it. */
        exec_pending = false;
        f->r15 = f->r14 = f->r13 = f->r12 = 0;
        f->rbp = f->rbx = f->r10 = f->r9 = f->r8 = 0;
        f->rdx = f->rsi = f->rdi = 0;
        f->rip = exec_entry;
        f->rflags = 0x202;
        f->nr = 0;
        return;
    }
    f->nr = (uint64_t)ret;
    if (syscall_take_yield())
        syscall_yield(f, user_rsp);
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

/* ------------------------------------------------------------ selftests */

/* Run a test payload with its output captured in a pipe.  proc_run resets the
 * process table, so this is only valid from the kernel context (self-test or
 * a shell builtin), never from inside a running program. */
static bool run_capture(fs_node *file, const char *cmdline,
                        char *buf, size_t cap, int *status) {
    pipe_t *pp = pipe_new(65536);
    if (!pp) return false;
    stream_t *out = stream_for_pipe(pp);
    if (!out) { pipe_free(pp); return false; }
    int rc = proc_run(file, 0, NULL, fs_root(), stream_null(), out, out, cmdline);
    size_t n = pipe_len(pp);
    if (n >= cap) n = cap - 1;
    pipe_read(pp, buf, n);
    buf[n] = 0;
    kfree(out);
    pipe_free(pp);
    if (status) *status = rc;
    return true;
}

/* execve must replace the image in place: the marker before the call is
 * visible, the program after it runs with the argv we passed, the failing
 * exec leaves the caller alive with the same pid, and the instruction after
 * the successful call is never reached. */
bool proc_exec_selftest(void) {
    fs_node *f = fs_lookup("/bin/exectest");
    if (!f) return false;
    char out[8192];
    int status = -1;
    if (!run_capture(f, "exectest", out, sizeof out, &status)) return false;
    bool ok = status == 0;
    ok = ok && strstr(out, "EXEC-BEFORE") != NULL;
    ok = ok && strstr(out, "EXEC-ENOENT") != NULL;
    ok = ok && strstr(out, "EXEC-PID-KEPT") != NULL;
    ok = ok && strstr(out, "Linux ELF64") != NULL;
    ok = ok && strstr(out, "argc=2") != NULL;
    ok = ok && strstr(out, "argv[0]=execed-name") != NULL;
    ok = ok && strstr(out, "EXEC-FAILED") == NULL;
    return ok;
}

/* Drive the real scheduler table: three runnable processes with different
 * nice values must be selected high-to-low, and a process that has waited
 * long enough must overtake a higher-priority one instead of starving. */
bool sched_priority_selftest(void) {
    proc_reset();
    current_proc = NULL;
    proc_t *lo = proc_alloc();
    proc_t *hi = proc_alloc();
    proc_t *mid = proc_alloc();
    if (!lo || !hi || !mid) { proc_reset(); return false; }
    lo->nice = 10;
    hi->nice = -5;
    mid->nice = 0;

    bool ok = proc_next_ready() == hi;
    current_proc = hi;
    hi->state = PROC_RUNNING;
    ok = ok && proc_next_ready() == mid;
    current_proc = mid;
    mid->state = PROC_RUNNING;
    ok = ok && proc_next_ready() == lo;

    /* Equal priority must round-robin rather than always pick the same one. */
    current_proc = NULL;
    lo->state = mid->state = PROC_READY;
    lo->nice = mid->nice = 0;
    proc_t *first = proc_next_ready();
    current_proc = first;
    first->state = PROC_RUNNING;
    proc_t *second = proc_next_ready();
    ok = ok && first && second && first != second;

    /* Aging: a low-priority process that has waited 64*40 ticks wins. */
    current_proc = NULL;
    first->state = second->state = PROC_READY;
    first->nice = 19;
    first->wait_ticks = 64 * 40;
    second->nice = -20;
    second->wait_ticks = 0;
    ok = ok && proc_next_ready() == first;

    /* ...and after it runs, the credit is spent and the other wins again. */
    current_proc = first;
    first->state = PROC_RUNNING;
    first->wait_ticks = 0;
    ok = ok && proc_next_ready() == second;

    proc_reset();
    return ok;
}

/* Credentials: the starting context is root, an unprivileged process cannot
 * regain uid 0, mode bits are enforced on open, and world-readable files stay
 * readable after the drop.  The user half is /bin/credtest. */
bool cred_selftest(void) {
    fs_mkdir_p("/tmp");
    fs_node *secret = NULL;
    if (fs_create("/tmp/secret", &secret) < 0 || !secret) return false;
    secret->mode = 0600;
    secret->uid = 0;
    secret->gid = 0;
    fs_write(secret, 0, "classified\n", 11);

    fs_node *world = NULL;
    if (fs_create("/tmp/world", &world) < 0 || !world) { fs_unlink("/tmp/secret"); return false; }
    world->mode = 0644;
    world->uid = 0;
    world->gid = 0;
    fs_write(world, 0, "public\n", 7);

    bool perms = fs_permitted(secret, 0, 0, 6, true) &&
                 !fs_permitted(secret, 1000, 1000, 4, false) &&
                 !fs_permitted(secret, 1000, 1000, 2, false) &&
                 fs_permitted(world, 1000, 1000, 4, false) &&
                 !fs_permitted(world, 1000, 1000, 2, false);

    fs_node *f = fs_lookup("/bin/credtest");
    char out[4096];
    int status = -1;
    bool ran = f && run_capture(f, "credtest", out, sizeof out, &status);
    bool ok = perms && ran && status == 0 &&
              strstr(out, "CRED-ROOT") != NULL &&
              strstr(out, "CRED-OK") != NULL &&
              strstr(out, "CRED-FAIL") == NULL;

    fs_unlink("/tmp/secret");
    fs_unlink("/tmp/world");
    return ok;
}
