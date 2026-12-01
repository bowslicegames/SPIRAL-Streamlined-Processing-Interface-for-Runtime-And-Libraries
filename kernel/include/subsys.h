/* Spiral - restartable system sections (soft reboot) */
#ifndef SPIRAL_SUBSYS_H
#define SPIRAL_SUBSYS_H

#include "kernel.h"
#include "fs.h"

#define SUBSYS_MAX 10

typedef enum {
    SUBSYS_DOWN = 0,
    SUBSYS_UP,
    SUBSYS_BUSY,
    SUBSYS_FAILED,
} subsys_state_t;

typedef struct subsys {
    const char *id;        /* short name used on the command line */
    const char *title;     /* one-line description */
    const char *note;      /* what a restart does, or why it cannot */
    bool core;             /* not restartable in place */
    bool booted;           /* already running when the registry was built */
    bool (*start)(void);   /* boot and restart path (idempotent) */
    void (*quiesce)(void); /* detach the section before start() */
} subsys_t;

void  subsys_init(void);
int   subsys_count(void);
const subsys_t *subsys_at(int i);
subsys_state_t subsys_state_at(int i);
int   subsys_find(const char *id);
const char *subsys_state_name(subsys_state_t s);
uint64_t subsys_restarts(int i);
uint64_t subsys_last_us(int i);

/* Restart one section: quiesce, then replay its boot start() path.  Other
 * sections keep their state; the caller pumps the desktop around it. */
bool  subsys_restart(int index, stream_t *log);
bool  subsys_restart_by_name(const char *id, stream_t *log);

/* Restart every restartable section, one at a time, in dependency order.
 * Between sections the UI is serviced and the clock keeps ticking, which is
 * what makes a rolling update non-disruptive. */
int   subsys_rolling_restart(stream_t *log);
bool  subsys_busy(void);

/* Verify that a restart of every section leaves the system usable. */
int   subsys_selftest(stream_t *log, int *checks);

int   subsys_initrd_files(void);
uint64_t subsys_initrd_bytes(void);

void  fs_start(void);

#endif /* SPIRAL_SUBSYS_H */
