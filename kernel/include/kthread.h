/* Spiral - cooperative kernel threads
 *
 * Kernel threads have their own kernel stack and a saved kernel context, but
 * no user address space.  They are scheduled cooperatively: a thread yields
 * with kthread_yield() (or exits), and the kernel returns to the caller that
 * joined it.  This is deliberately smaller than the preemptive process
 * scheduler: the timer never switches a kernel thread in the middle of a
 * kernel data structure.
 */
#ifndef SPIRAL_KTHREAD_H
#define SPIRAL_KTHREAD_H

#include "kernel.h"

#define KTHREAD_MAX 8
#define KTHREAD_STACK (16 * 1024)

typedef void (*kthread_fn)(void *arg);

typedef enum {
    KTHREAD_FREE = 0,
    KTHREAD_READY,
    KTHREAD_RUNNING,
    KTHREAD_BLOCKED,   /* in kthread_join(), waiting for another thread */
    KTHREAD_DONE,
} kthread_state_t;

int  kthread_create(kthread_fn fn, void *arg, const char *name);
int  kthread_join(int id);
void kthread_yield(void);
void kthread_exit(void) __attribute__((noreturn));
int  kthread_self(void);
int  kthread_count(void);
void kthread_reset(void);
bool kthread_selftest(void);
bool kthread_reuse_selftest(void);
bool kthread_completion_selftest(void);
bool kthread_wait_selftest(void);
bool kthread_multi_wait_selftest(void);
bool kthread_mixed_wait_selftest(void);
uint64_t kthread_stack_guard_checks(void);

/* Called by the assembly entry stub. */
void kthread_body(kthread_fn fn, void *arg);

#endif /* SPIRAL_KTHREAD_H */
