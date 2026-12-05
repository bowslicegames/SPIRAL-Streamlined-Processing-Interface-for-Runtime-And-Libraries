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
    uint64_t started_ms;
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

#endif /* SPIRAL_SMP_H */
