/* Spiral - cooperative kernel threads */
#include "kthread.h"
#include "proc.h"

extern int  cpu_saveland(kernel_ctx_t *ctx);
extern void cpu_longland(kernel_ctx_t *ctx) __attribute__((noreturn));
extern void kthread_entry(void);

typedef struct {
    kthread_state_t state;
    int id;
    kthread_fn fn;
    void *arg;
    char name[32];
    kernel_ctx_t ctx;
    uint8_t stack[KTHREAD_STACK] __attribute__((aligned(16)));
} kthread_t;

static kthread_t threads[KTHREAD_MAX];
static kthread_t *current;
static kernel_ctx_t *host_ctx;       /* the joining call's own stack context */
static bool host_active;
static int host_wait_id;
static int next_id = 1;

static kthread_t *kthread_get(int id) {
    if (id <= 0) return NULL;
    for (int i = 0; i < KTHREAD_MAX; i++) {
        if (threads[i].state != KTHREAD_FREE && threads[i].id == id) return &threads[i];
    }
    return NULL;
}

static kthread_t *next_ready(kthread_t *skip) {
    int start = skip ? (int)(skip - threads) : -1;
    for (int n = 1; n <= KTHREAD_MAX; n++) {
        kthread_t *t = &threads[(start + n + KTHREAD_MAX) % KTHREAD_MAX];
        if (t->state == KTHREAD_READY) return t;
    }
    return NULL;
}

static void kthread_activate(kthread_t *t) {
    current = t;
    arch_set_kernel_stack((uint64_t)t->stack + sizeof t->stack);
    cpu_longland(&t->ctx);
}

/* Run the next ready thread, or return to the host that joined it.  Called
 * with the current thread's context already saved. */
static void kthread_schedule(void) __attribute__((noreturn));
static void kthread_schedule(void) {
    kthread_t *next = next_ready(current);
    if (next) {
        next->state = KTHREAD_RUNNING;
        kthread_activate(next);
    }
    if (host_active && host_ctx) {
        host_active = false;
        host_wait_id = 0;
        current = NULL;
        cpu_longland(host_ctx);
    }
    kpanic("kernel thread schedule with no runnable context");
}

void kthread_body(kthread_fn fn, void *arg) {
    if (fn) fn(arg);
    kthread_exit();
}

void kthread_exit(void) {
    int id = current ? current->id : -1;
    if (current) {
        current->state = KTHREAD_DONE;
        current = NULL;
    }
    /* A join returns as soon as its own target exits; other ready threads
     * stay queued for a later join instead of holding this caller hostage. */
    if (host_active && host_ctx && id == host_wait_id) {
        host_active = false;
        host_wait_id = 0;
        cpu_longland(host_ctx);
    }
    kthread_schedule();
}

void kthread_yield(void) {
    kthread_t *t = current;
    if (!t) return;
    if (cpu_saveland(&t->ctx) != 0) return;   /* resumed by the scheduler */
    t->state = KTHREAD_READY;
    kthread_schedule();
}

int kthread_create(kthread_fn fn, void *arg, const char *name) {
    if (!fn) return -EINVAL;
    for (int i = 0; i < KTHREAD_MAX; i++) {
        kthread_t *t = &threads[i];
        if (t->state != KTHREAD_FREE) continue;
        memset(t, 0, sizeof *t);
        t->id = next_id++;
        t->fn = fn;
        t->arg = arg;
        t->state = KTHREAD_READY;
        if (name) {
            strncpy(t->name, name, sizeof t->name - 1);
            t->name[sizeof t->name - 1] = 0;
        }
        uint64_t top = (uint64_t)t->stack + sizeof t->stack;
        top &= ~0xFULL;
        t->ctx.rsp = top;
        t->ctx.rbx = (uint64_t)fn;       /* kthread_entry loads the arguments */
        t->ctx.r12 = (uint64_t)arg;
        t->ctx.rip = (uint64_t)kthread_entry;
        return t->id;
    }
    return -ENOMEM;
}

/* Reaping frees the slot: without it every joined thread leaked a table entry
 * and KTHREAD_MAX sequential joins exhausted the pool for the rest of the
 * boot.  Only the bookkeeping is cleared; the stack belongs to nobody once
 * the thread is done. */
static void kthread_reap(kthread_t *t) {
    if (!t) return;
    t->state = KTHREAD_FREE;
    t->id = 0;
    t->fn = NULL;
    t->arg = NULL;
    t->name[0] = 0;
}

int kthread_join(int id) {
    kthread_t *t = kthread_get(id);
    if (!t) return -EINVAL;
    if (t->state == KTHREAD_DONE) { kthread_reap(t); return 0; }
    if (current || host_active) return -EDEADLK;  /* no nested/concurrent join */
    if (t->state == KTHREAD_RUNNING) return -EDEADLK;

    kernel_ctx_t joiner;
    host_ctx = &joiner;
    host_wait_id = id;
    if (cpu_saveland(&joiner) != 0) {
        /* The target's exit resumed this caller. */
        host_ctx = NULL;
        if (t->state == KTHREAD_DONE) kthread_reap(t);
        return 0;
    }
    host_active = true;
    if (next_ready(NULL) == NULL) {
        host_active = false;
        host_wait_id = 0;
        host_ctx = NULL;
        return -EINVAL;
    }
    kthread_schedule();
}

int kthread_self(void) { return current ? current->id : -1; }

int kthread_count(void) {
    int n = 0;
    for (int i = 0; i < KTHREAD_MAX; i++)
        if (threads[i].state == KTHREAD_READY || threads[i].state == KTHREAD_RUNNING)
            n++;
    return n;
}

void kthread_reset(void) {
    current = NULL;
    host_active = false;
    host_wait_id = 0;
    host_ctx = NULL;
    memset(threads, 0, sizeof threads);
    next_id = 1;
}

static volatile int test_counter;
static volatile int test_runs;

static void kthread_test_worker(void *arg) {
    int add = (int)(uintptr_t)arg;
    int loops = add == 2 ? 8 : 4;
    for (int i = 0; i < loops; i++) {
        test_counter += add;
        test_runs++;
        kthread_yield();
    }
}

static void kthread_reuse_worker(void *arg) { (void)arg; }

/* Sequential create/join must not run out of slots. */
bool kthread_reuse_selftest(void) {
    kthread_reset();
    bool ok = true;
    for (int round = 0; round < 3 * KTHREAD_MAX && ok; round++) {
        int id = kthread_create(kthread_reuse_worker, NULL, "kt-reuse");
        if (id < 0) { ok = false; break; }
        ok = kthread_join(id) == 0;
    }
    ok = ok && kthread_count() == 0;
    kthread_reset();
    return ok;
}

bool kthread_selftest(void) {
    kthread_reset();
    test_counter = 0;
    test_runs = 0;
    int a = kthread_create(kthread_test_worker, (void *)(uintptr_t)1, "kt-a");
    int b = kthread_create(kthread_test_worker, (void *)(uintptr_t)2, "kt-b");
    if (a < 0 || b < 0) {
        kthread_reset();
        return false;
    }
    /* Join a alone: b is still ready, so this also proves join is not waiting
     * for every runnable thread. */
    bool ok = kthread_join(a) == 0;
    ok = ok && kthread_count() > 0;
    ok = ok && kthread_join(b) == 0;
    ok = ok && test_counter == 20 && test_runs == 12;
    kthread_reset();
    return ok;
}
