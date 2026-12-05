/* Spiral - symmetric multiprocessing
 *
 * The MADT lists the enabled processors.  Every application processor starts
 * through a 16-bit trampoline copied below 1 MiB, switches to long mode with
 * the kernel's page tables, loads its own GDT/TSS and stack, enables its local
 * APIC and parks in an idle loop.  Inter-processor interrupts use vector 0xF0
 * and are counted per CPU, which is what the self-test checks.
 */
#ifndef SPIRAL_SMP_H
#define SPIRAL_SMP_H

#include "kernel.h"

#define SMP_MAX_CPUS      16
#define SMP_STACK_SIZE    16384
#define SMP_IPI_VECTOR    0xF0
#define SMP_TRAMPOLINE    0x8000
#define SMP_TRAMP_DATA    0x8F00
#define SMP_TRAMP_GDT     0x8F40
#define SMP_TRAMP_GDTR    0x8F80

typedef struct {
    bool     online;
    int      index;
    uint32_t apic_id;
    uint64_t stack_top;
    uint64_t ipis;              /* IPIs this CPU has taken */
    uint8_t  gdt[8 * 8] __attribute__((aligned(16)));
    uint8_t  tss[104] __attribute__((aligned(16)));
    uint8_t  stack[SMP_STACK_SIZE] __attribute__((aligned(16)));
} smp_cpu_t;

/* Start the APs.  Returns the number of online CPUs (at least 1). */
int  smp_boot(void);
int  smp_cpu_count(void);
int  smp_cpu_index(void);
uint32_t smp_apic_id(void);
bool smp_send_ipi(int cpu);
void smp_ipi(void);
bool smp_selftest(void);

/* A small work queue executed by the application processors.  The BSP queues
 * a function and wakes the APs with an IPI; APs run jobs in their idle loop.
 * Jobs run with interrupts enabled and may be interrupted, so they must not
 * sleep or block.  smp_queue_work returns false on a one-CPU system or when
 * the queue is full; it never silently drops work.  This is the foundation
 * for per-CPU scheduling, not a process scheduler. */
typedef void (*smp_work_fn)(void *arg);
bool smp_queue_work(smp_work_fn fn, void *arg);
uint64_t smp_work_done(void);
uint32_t smp_work_cpu_mask(void);
bool smp_work_selftest(void);

#endif /* SPIRAL_SMP_H */
