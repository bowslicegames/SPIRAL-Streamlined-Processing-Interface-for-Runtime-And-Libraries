/* Spiral - ticket spinlock
 *
 * A fair lock built from one locked xadd (the ticket) and one ordered store
 * (the turn).  It is the primitive the AP startup and any shared state will
 * use, and it already guards the syscall logger.  On today's single-CPU
 * cooperative kernel it never blocks, but the instruction sequence is the
 * real one, so it stays correct when a second CPU starts.
 */
#ifndef SPIRAL_SPINLOCK_H
#define SPIRAL_SPINLOCK_H

#include "kernel.h"

typedef struct {
    volatile uint32_t next;   /* next ticket to hand out */
    volatile uint32_t owner;  /* ticket currently allowed in */
} spinlock_t;

static inline uint32_t spin_xadd(uint32_t *p, uint32_t v) {
    __asm__ volatile("lock xaddl %0, %1" : "+r"(v), "+m"(*p) : : "memory");
    return v;
}

static inline void spin_lock(spinlock_t *l) {
    uint32_t ticket = spin_xadd((uint32_t *)&l->next, 1);
    while (l->owner != ticket)
        __asm__ volatile("pause" ::: "memory");
}

static inline void spin_unlock(spinlock_t *l) {
    __asm__ volatile("movl %1, %0"
                     : "=m"(l->owner) : "r"(l->owner + 1) : "memory");
}

#endif /* SPIRAL_SPINLOCK_H */
