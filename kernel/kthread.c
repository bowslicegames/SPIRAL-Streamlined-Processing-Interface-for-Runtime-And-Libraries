/* Spiral - cooperative kernel threads with completion signalling
 *
 * Kernel threads have their own kernel stack and a saved kernel context, but
 * no user address space.  They are scheduled cooperatively: a thread yields
 * with kthread_yield() (or exits), and the kernel returns to the caller that
 * joined it.  This is deliberately smaller than the preemptive process
 * scheduler: the timer never switches a kernel thread in the middle of a
 * kernel data structure.
 *
 * A join returns only after the target's function body has returned.  The
 * target sets `finished` in kthread_exit() before it can ever resume the
 * joiner, and kthread_join() re-checks both `finished` and `state` after
 * every resume, so a spurious wake-up cannot report success early.
 *
 * Each stack has a guard word at its base and every protected frame has a
 * compiler canary (see stackprotect.c).  The guard is checked before a thread
 * runs, when it exits and before its slot is reaped.
 */
#include "kthread.h"
#include "proc.h"

extern int  cpu_saveland(kernel_ctx_t *ctx);
extern void cpu_longland(kernel_ctx_t *ctx) __attribute__((noreturn));
extern void kthread_entry(void);

#define KTHREAD_GUARD 0x4B54485245414447ULL   /* "KTHREADG" */

typedef struct {
    kthread_state_t state;
    bool finished;                 /* body returned; set before DONE */
    int id;
    kthread_fn fn;
    void *arg;
    char name[32];
    kernel_ctx_t ctx;
    int join_target;               /* id it is blocked on, 0 if none */
    int waiters;                   /* joins in flight, host or thread */
    uint64_t guard;                /* catches an overflow past the stack base */
    uint8_t stack[KTHREAD_STACK] __attribute__((aligned(16)));
} kthread_t;

static kthread_t threads[KTHREAD_MAX];
static kthread_t *current;
static kernel_ctx_t *host_ctx;       /* the joining call's own stack context */
static bool host_active;
static int host_wait_id;
static int next_id = 1;
static uint64_t guard_checks;

static kthread_t *kthread_get(int id) {
    if (id <= 0) return NULL;
    for (int i = 0; i < KTHREAD_MAX; i++) {
        if (threads[i].state != KTHREAD_FREE && threads[i].id == id) return &threads[i];
    }
    return NULL;
}

static void kthread_check_stack(kthread_t *t) {
    uint64_t want = KTHREAD_GUARD ^ (uint64_t)(uint32_t)t->id;
    if (t->guard != want)
        kpanic("kernel thread %d (%s): stack overflowed its bottom guard",
               t->id, t->name[0] ? t->name : "unnamed");
    guard_checks++;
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
    kthread_check_stack(t);
    current = t;
    arch_set_kernel_stack((uint64_t)t->stack + sizeof t->stack);
    cpu_longland(&t->ctx);
}

/* Run the next ready thread, or return to the host that joined a thread.
 * Called with the current thread's context already saved. */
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

/* Wake every thread blocked on t.  The target stays KTHREAD_DONE until the
 * last waiter has consumed the result, so a waiter can still dereference the
 * slot it was waiting on; kthread_finish_join() reaps when the count is zero. */
static void kthread_wake_joiners(kthread_t *t) {
    for (int i = 0; i < KTHREAD_MAX; i++) {
        kthread_t *w = &threads[i];
        if (w->state == KTHREAD_BLOCKED && w->join_target == t->id) {
            w->join_target = 0;
            w->state = KTHREAD_READY;
        }
    }
}

void kthread_exit(void) {
    kthread_t *t = current;
    if (!t) kpanic("kthread_exit called outside a kernel thread");
    kthread_check_stack(t);
    /* Publish completion before the state change: a joiner that observes
     * KTHREAD_DONE must also observe finished == true. */
    t->finished = true;
    __asm__ volatile("" ::: "memory");
    t->state = KTHREAD_DONE;
    current = NULL;
    kthread_wake_joiners(t);

    /* A join returns as soon as its own target exits; other ready threads
     * stay queued for a later join instead of holding this caller hostage. */
    if (host_active && host_ctx && t->id == host_wait_id) {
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
        t->guard = KTHREAD_GUARD ^ (uint64_t)(uint32_t)t->id;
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
    kthread_check_stack(t);
    t->state = KTHREAD_FREE;
    t->id = 0;
    t->fn = NULL;
    t->arg = NULL;
    t->name[0] = 0;
    t->finished = false;
    t->waiters = 0;
    t->join_target = 0;
}

/* Finish a join that has observed the target complete.  Every join counts as
 * one waiter exactly once; the slot is reaped only after the last one has the
 * result, so one joiner can never free the table entry under another. */
static int kthread_finish_join(kthread_t *t) {
    if (!t->finished)
        kpanic("kernel thread %d: DONE without a completed body", t->id);
    if (t->waiters > 0) t->waiters--;
    if (t->waiters == 0) kthread_reap(t);
    return 0;
}

/* A kernel thread joining another saves its own continuation and blocks; the
 * target's exit wakes it.  The wait list is the thread table itself, scanned
 * by kthread_wake_joiners(), so no separate queue node can leak. */
static int kthread_join_as_thread(kthread_t *self, kthread_t *t) {
    self->join_target = t->id;
    if (cpu_saveland(&self->ctx) != 0) {
        self->join_target = 0;
        if (t->state != KTHREAD_DONE)
            kpanic("thread %d woken from join but target %d is not done",
                   self->id, t->id);
        return kthread_finish_join(t);
    }
    self->state = KTHREAD_BLOCKED;
    kthread_schedule();
}

int kthread_join(int id) {
    kthread_t *t = kthread_get(id);
    if (!t) return -EINVAL;
    if (t == current) return -EDEADLK;          /* self-join cannot complete */
    if (t->state == KTHREAD_DONE) {
        t->waiters++;
        return kthread_finish_join(t);
    }
    if (t->state != KTHREAD_READY) return -EDEADLK;

    t->waiters++;
    if (current) return kthread_join_as_thread(current, t);
    if (host_active) {                           /* one host join at a time */
        t->waiters--;
        return -EDEADLK;
    }

    for (;;) {
        kernel_ctx_t joiner;
        host_ctx = &joiner;
        host_wait_id = id;
        if (cpu_saveland(&joiner) != 0) {
            /* The target's exit resumed this caller.  Re-check completion:
             * this branch is the only place a join could otherwise report
             * success for a thread that has not finished. */
            host_ctx = NULL;
            host_wait_id = 0;
            if (t->state == KTHREAD_DONE) return kthread_finish_join(t);
            /* Some other thread exited while this join was waiting and the
             * target was not runnable yet; go back for another round. */
            continue;
        }
        host_active = true;
        if (t->state == KTHREAD_DONE) {
            host_active = false;
            host_ctx = NULL;
            host_wait_id = 0;
            return kthread_finish_join(t);
        }
        if (next_ready(NULL) == NULL) {
            host_active = false;
            host_ctx = NULL;
            host_wait_id = 0;
            t->waiters--;
            return -EDEADLK;   /* target is not runnable and is not done */
        }
        kthread_schedule();
    }
}

int kthread_self(void) { return current ? current->id : -1; }

/* Every thread that can still run or be woken counts as live.  A blocked
 * joiner is therefore visible to the leak checks, and so is a DONE target
 * whose result has not reached its last waiter yet: reaping it early would
 * zero the slot that waiter is about to read. */
int kthread_count(void) {
    int n = 0;
    for (int i = 0; i < KTHREAD_MAX; i++) {
        kthread_state_t s = threads[i].state;
        if (s == KTHREAD_READY || s == KTHREAD_RUNNING || s == KTHREAD_BLOCKED ||
            (s == KTHREAD_DONE && threads[i].waiters > 0))
            n++;
    }
    return n;
}

uint64_t kthread_stack_guard_checks(void) { return guard_checks; }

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

static volatile int completion_marks[2];

static void kthread_completion_worker(void *arg) {
    int slot = (int)(uintptr_t)arg;
    if (slot >= 0 && slot < 2) completion_marks[slot] = 1;
    /* No yield: the marker is the last thing the body does, so a join that
     * returns with mark == 0 returned before the body completed. */
}

/* Prove both join orderings: a target that completes while the joiner waits,
 * and a target that had already exited before join was called.  A join must
 * not report success until the target body has set its marker. */
static volatile int wait_target_mark, wait_joiner_mark, wait_joiner_ok;
static volatile int wait_joiner_runs;
static volatile int self_join_rc;

static volatile int multi_target_mark;
static struct {
    int target;
    volatile int ok;
    volatile int done;
    volatile int runs;
} multi_join[2];

static void multi_target_worker(void *arg) {
    (void)arg;
    kthread_yield();
    multi_target_mark = 1;
}

static void multi_join_worker(void *arg) {
    int i = (int)(uintptr_t)arg;
    multi_join[i].runs++;
    multi_join[i].ok = kthread_join(multi_join[i].target) == 0;
    multi_join[i].done = 1;
}

static volatile int mixed_target_mark, mixed_joiner_ok, mixed_joiner_runs;

static void mixed_target_worker(void *arg) {
    (void)arg;
    kthread_yield();
    mixed_target_mark = 1;
}

static void mixed_joiner_worker(void *arg) {
    int id = (int)(uintptr_t)arg;
    mixed_joiner_runs++;
    mixed_joiner_ok = kthread_join(id) == 0;
}

static void wait_target_worker(void *arg) {
    (void)arg;
    /* Yield first so the joiner blocks on a live, READY target instead of
     * taking the already-DONE fast path. */
    kthread_yield();
    wait_target_mark = 1;
}

static void wait_joiner_worker(void *arg) {
    int id = (int)(uintptr_t)arg;
    wait_joiner_runs++;
    wait_joiner_ok = kthread_join(id) == 0;
    wait_joiner_mark = 1;
}

static void self_join_worker(void *arg) {
    (void)arg;
    self_join_rc = kthread_join(kthread_self());
}

/* A kernel thread joining another must block, be woken by its target's exit
 * and only then return success.  A self-join must report EDEADLK instead of
 * blocking forever. */
bool kthread_wait_selftest(void) {
    kthread_reset();
    wait_target_mark = wait_joiner_mark = wait_joiner_ok = 0;
    wait_joiner_runs = 0;
    self_join_rc = 0;

    int target = kthread_create(wait_target_worker, NULL, "kt-target");
    if (target < 0) { kthread_reset(); return false; }
    int joiner = kthread_create(wait_joiner_worker, (void *)(uintptr_t)target, "kt-join");
    if (joiner < 0) { kthread_reset(); return false; }

    bool ok = kthread_join(joiner) == 0;
    ok = ok && wait_joiner_ok && wait_joiner_mark && wait_target_mark;
    ok = ok && wait_joiner_runs == 1;   /* resumed, not restarted */

    int self = kthread_create(self_join_worker, NULL, "kt-self");
    ok = ok && self >= 0 && kthread_join(self) == 0;
    ok = ok && self_join_rc == -EDEADLK;
    ok = ok && kthread_count() == 0;
    kthread_reset();
    return ok;
}

/* Two threads joining one target: the target must stay in the table until the
 * second joiner has its result, and both joins must return success.  Reaping
 * on the first finish would zero the slot the second waiter is about to read. */
bool kthread_multi_wait_selftest(void) {
    kthread_reset();
    multi_target_mark = 0;
    multi_join[0].ok = multi_join[0].done = multi_join[0].runs = 0;
    multi_join[1].ok = multi_join[1].done = multi_join[1].runs = 0;

    int target = kthread_create(multi_target_worker, NULL, "kt-mtarget");
    if (target < 0) { kthread_reset(); return false; }
    multi_join[0].target = target;
    multi_join[1].target = target;
    int j1 = kthread_create(multi_join_worker, (void *)(uintptr_t)0, "kt-mjoin0");
    int j2 = kthread_create(multi_join_worker, (void *)(uintptr_t)1, "kt-mjoin1");
    if (j1 < 0 || j2 < 0) { kthread_reset(); return false; }

    bool ok = kthread_join(j1) == 0;
    ok = ok && multi_join[0].ok && multi_join[0].done;
    /* j2 has been woken by now but has not finished; joining it must still
     * find the target slot and complete its own join. */
    ok = ok && kthread_join(j2) == 0;
    ok = ok && multi_join[1].ok && multi_join[1].done;
    ok = ok && multi_join[0].runs == 1 && multi_join[1].runs == 1;
    ok = ok && multi_target_mark;
    ok = ok && kthread_count() == 0;
    kthread_reset();
    return ok;
}

/* A host join and a thread join on the same target: the host's finish leaves
 * the target DONE with one waiter, the woken thread drains it, and the live
 * count exposes the unreaped target until that thread has run. */
bool kthread_mixed_wait_selftest(void) {
    kthread_reset();
    mixed_target_mark = mixed_joiner_ok = mixed_joiner_runs = 0;

    int target = kthread_create(mixed_target_worker, NULL, "kt-hytarget");
    if (target < 0) { kthread_reset(); return false; }
    int joiner = kthread_create(mixed_joiner_worker,
                                (void *)(uintptr_t)target, "kt-thjoiner");
    if (joiner < 0) { kthread_reset(); return false; }

    /* The host waits for the target itself; the thread waiter is woken but has
     * not run yet, so the target must still be in the table. */
    bool ok = kthread_join(target) == 0 && mixed_target_mark;
    ok = ok && kthread_count() == 2;
    ok = ok && kthread_join(joiner) == 0 && mixed_joiner_ok;
    ok = ok && mixed_joiner_runs == 1;
    ok = ok && kthread_count() == 0;
    kthread_reset();
    return ok;
}

bool kthread_completion_selftest(void) {
    kthread_reset();
    completion_marks[0] = completion_marks[1] = 0;
    int a = kthread_create(kthread_completion_worker, (void *)(uintptr_t)0, "kt-done-a");
    int b = kthread_create(kthread_completion_worker, (void *)(uintptr_t)1, "kt-done-b");
    if (a < 0 || b < 0) {
        kthread_reset();
        return false;
    }
    /* Joining b runs a to completion first, then b.  b's join may only return
     * once b's body has run. */
    bool ok = kthread_join(b) == 0 && completion_marks[1] == 1;
    /* a exited before this join, so this is the already-DONE path. */
    ok = ok && kthread_join(a) == 0 && completion_marks[0] == 1;
    /* A reaped id is not joinable again: success here would mean the slot was
     * tracking a thread that no longer exists. */
    ok = ok && kthread_join(a) == -EINVAL;
    ok = ok && kthread_count() == 0;
    ok = ok && kthread_stack_guard_checks() > 0;
    kthread_reset();
    return ok;
}
