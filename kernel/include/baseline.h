/* Spiral - the hardware baseline
 *
 * QEMU is one test machine, not the target.  The baseline names what any
 * machine must provide to run Spiral well -- a standard boot handoff, long
 * mode, NX and write-protected kernel pages, enough RAM, ACPI, a PCI bus --
 * and what is optional -- a disk, a linear framebuffer, a NIC and SMEP/SMAP.
 *
 * Every target is measured on the machine that actually booted, so the same
 * `baseline` command answers "can this machine run Spiral?" on real hardware,
 * in another hypervisor or in QEMU.  docs/BASELINE.md explains the Windows
 * comparison behind the numbers.
 */
#ifndef SPIRAL_BASELINE_H
#define SPIRAL_BASELINE_H

#include "kernel.h"
#include "fs.h"

typedef enum {
    BASELINE_REQUIRED = 0,
    BASELINE_RECOMMENDED,
} baseline_level_t;

typedef struct {
    const char *id;
    const char *label;
    const char *target;
    baseline_level_t level;
} baseline_target_t;

typedef struct {
    const char *id;
    const char *label;
    bool        pass;
    bool        required;
    char        detail[80];
} baseline_result_t;

#define BASELINE_MAX_TARGETS 12
#define BASELINE_BOOT_LIMIT_MS 3000u
#define BASELINE_RAM_LIMIT_MIB 128u
#define BASELINE_DISK_LIMIT_MIB 16u

const baseline_target_t *baseline_targets(int *count);

/* Record the tick count at which the shell became ready.  kmain calls this
 * once, before the self-test, so the boot-time target is measured to the same
 * point on every machine. */
void     baseline_note_boot(uint64_t ms);
uint64_t baseline_boot_ms(void);

/* Measure every target on the running machine.  Returns the number written
 * (at most BASELINE_MAX_TARGETS, at most `max`). */
int  baseline_measure(baseline_result_t *out, int max);
/* True when every required target passes. */
bool baseline_meets(void);
void baseline_summary(stream_t *out);
void baseline_boot_line(void);
int  baseline_selftest(stream_t *out);

#endif /* SPIRAL_BASELINE_H */
