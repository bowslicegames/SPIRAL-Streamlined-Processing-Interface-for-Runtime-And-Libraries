/* Spiral - restartable system sections (soft reboot)
 *
 * A "soft reboot" here does not reset the machine.  The kernel is split into
 * sections that own a piece of state and a start() function that rebuilds it,
 * and a restart runs exactly the same start() path the boot used after
 * detaching the old state:
 *
 *   console   VGA text + COM1 line discipline
 *   fs        the ramfs view: re-imports the boot initrd over the live tree
 *   input     PS/2 keyboard, mouse and the touch digitizer
 *   graphics  keeps the mode, repaints, re-centers the pointer
 *   shell     conch session state: cwd, variables, aliases, history
 *   desktop   window manager state and its redraw surface
 *   personas  process/address-space state used by the four loaders
 *
 * Everything else (paging, the heap, the interrupt controllers, the timer)
 * is the core: it is listed for honesty but has no restart path, because
 * there is no way to rebuild it underneath running code.
 *
 * The value of the split is the loop in subsys_rolling_restart(): sections go
 * down and come back one at a time while the timer and the desktop keep
 * running, so a session only loses the section being bounced, not the
 * machine.  A single start() is synchronous and short (tens of microseconds
 * to a few milliseconds); keys already queued survive the input section's
 * restart and are delivered afterwards.
 */
#include "subsys.h"
#include "gfx.h"
#include "proc.h"
#include "shell.h"
#include "fwcfg.h"
#include "desktop.h"
#include "store.h"
#include "installer.h"
#include "apps.h"
#include "net.h"

extern const uint8_t _binary_initrd_tar_start[];
extern const uint8_t _binary_initrd_tar_end[];

static subsys_t table[SUBSYS_MAX];
static int table_len;
static bool busy;

static uint64_t stat_restarts[SUBSYS_MAX];
static uint64_t stat_last_us[SUBSYS_MAX];
static bool stat_last_ok[SUBSYS_MAX];
static bool fs_booted;

/* ------------------------------------------------------------------ fs */

void fs_start(void) {
    if (!fs_booted) {
        fs_init();
        fs_booted = true;
    }
    size_t len = (size_t)(_binary_initrd_tar_end - _binary_initrd_tar_start);
    if (len > 512) tar_unpack(fs_root(), _binary_initrd_tar_start, len);
}

static bool start_fs(void) {
    fs_start();
    return fs_lookup("/etc/motd") != NULL;
}

/* A home directory with something in it: the Files app needs somewhere to
 * start, and the Editor needs a real file to demonstrate saving. */
static void seed_home(void) {
    fs_mkdir_p("/home/user");
    if (fs_lookup("/home/user/welcome.txt")) return;
    fs_node *f = NULL;
    if (fs_create("/home/user/welcome.txt", &f) < 0 || !f) return;
    static const char text[] =
        "Welcome to Spiral OS.\n"
        "\n"
        "This file lives on the ATA disk, not in the boot image.  Edit it in\n"
        "the Editor window and press Ctrl+S: the store writes a new snapshot\n"
        "and this text is still here after a reboot.\n"
        "\n"
        "From conch you can do the same thing:\n"
        "  echo hello > /home/user/notes.txt\n"
        "  sync\n"
        "\n"
        "Applications install with:  app install /path/to/binary\n";
    fs_write(f, 0, text, sizeof text - 1);
}

/* Storage is a section of its own: a restart re-probes the ATA channel and
 * reloads the newest saved snapshot over the live tree. */
static bool start_storage(void) {
    store_init();
    /* A partitioned disk is an installed system, not a snapshot store: run
     * from its spiralfs root and write back there. */
    if (!store_ready())
        installer_boot_volume((block_dev_t *)block_primary());
    apps_init();
    seed_home();
#ifdef SPIRAL_FWCFG
    /* Only a build that explicitly asked for the host inbox touches fw_cfg;
     * a normal image has no reference to the QEMU-specific ports at all. */
    fwcfg_import();
    apps_init();
#endif
    return true;
}

/* The network section owns the adapter, the socket table and the built-in
 * HTTP server.  A restart drops every connection and re-probes PCI. */
static void stop_network(void) {
    http_server_stop();
    net_init();
}

static bool start_network(void) {
    http_server_stop();
    net_init();
    return true;    /* a machine without a supported NIC is still a working system */
}

static bool start_input(void) {
    input_init();
    return input_ready();
}

static bool start_graphics(void) {
    bool ok = gfx_ready() || gfx_probe();
    if (ok) desktop_repaint();   /* keep the mode, repaint, re-center the pointer */
    return ok;
}

static bool start_shell(void) {
    shell_init();
    return true;
}

static bool start_desktop(void) {
    desktop_restart();
    return true;
}

static bool start_personas(void) {
    proc_reset();
    return true;
}

static bool start_console(void) {
    console_init();
    serial_init();
    return true;
}

/* ------------------------------------------------------------- registry */

static const subsys_t sections[] = {
    { "console", "text console", "clears and reinitialises VGA text + COM1",
      false, true, start_console, NULL },
    { "fs", "initrd and ramfs", "re-imports the boot image over the live tree",
      false, false, start_fs, NULL },
    { "storage", "persistent disk store", "reloads the newest saved snapshot from the ATA disk",
      false, false, start_storage, NULL },
    { "network", "ethernet and TCP/IP", "reinitialises the adapter and drops every socket",
      false, false, start_network, stop_network },
    { "input", "keyboard, mouse, touch", "re-runs device setup, clears input state",
      false, false, start_input, input_shutdown },
    { "graphics", "framebuffer and compositor", "repaints the screen and re-centers the pointer",
      false, false, start_graphics, NULL },
    { "shell", "conch session", "resets cwd, variables, aliases and history",
      false, false, start_shell, NULL },
    { "desktop", "window manager", "recreates windows and the taskbar",
      false, false, start_desktop, NULL },
    { "personas", "process runtimes", "drops process state and user mappings",
      false, false, start_personas, NULL },
    { "core", "paging, heap, PIC/PIT", "not restartable: no way to rebuild it underneath running code",
      true, true, NULL, NULL },
};

void subsys_init(void) {
    table_len = (int)ARRAY_LEN(sections);
    memcpy(table, sections, sizeof sections);
    busy = false;
    for (int i = 0; i < table_len; i++) {
        stat_restarts[i] = 0;
        stat_last_us[i] = 0;
        stat_last_ok[i] = true;
        if (table[i].booted) continue;
        if (table[i].core) continue;
        bool ok = table[i].start ? table[i].start() : true;
        table[i].booted = true;
        stat_last_ok[i] = ok;
    }
}

int subsys_count(void) { return table_len; }

const subsys_t *subsys_at(int i) {
    if (i < 0 || i >= table_len) return NULL;
    return &table[i];
}

subsys_state_t subsys_state_at(int i) {
    if (i < 0 || i >= table_len) return SUBSYS_DOWN;
    if (busy) return SUBSYS_BUSY;
    if (!table[i].booted) return SUBSYS_DOWN;
    return stat_last_ok[i] ? SUBSYS_UP : SUBSYS_FAILED;
}

int subsys_find(const char *id) {
    for (int i = 0; i < table_len; i++)
        if (!strcmp(table[i].id, id)) return i;
    return -1;
}

const char *subsys_state_name(subsys_state_t s) {
    switch (s) {
    case SUBSYS_UP: return "up";
    case SUBSYS_BUSY: return "busy";
    case SUBSYS_FAILED: return "failed";
    case SUBSYS_DOWN:
    default: return "down";
    }
}

uint64_t subsys_restarts(int i) { return (i >= 0 && i < table_len) ? stat_restarts[i] : 0; }
uint64_t subsys_last_us(int i) { return (i >= 0 && i < table_len) ? stat_last_us[i] : 0; }
bool subsys_busy(void) { return busy; }

int subsys_initrd_files(void) {
    int n = 0;
    fs_node *r = fs_root();
    if (!r) return 0;
    for (fs_node *c = r->children; c; c = c->next) {
        if (c->type == FS_DIR) {
            for (fs_node *g = c->children; g; g = g->next) n++;
            n++; /* the directory itself */
        } else n++;
    }
    return n;
}

uint64_t subsys_initrd_bytes(void) {
    return (uint64_t)(_binary_initrd_tar_end - _binary_initrd_tar_start);
}

/* -------------------------------------------------------------- restart */

/* Restart durations are measured in TSC cycles, and the cycle rate is not the
 * same on every machine (QEMU, KVM and real CPUs differ by an order of
 * magnitude).  Calibrate once against the PIT tick counter instead of
 * assuming 100 cycles/us. */
static uint64_t cycles_per_ms;

static uint64_t tsc_scale(void) {
    if (cycles_per_ms) return cycles_per_ms;
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    if (!(flags & 0x200)) {          /* interrupts off: the PIT cannot tick */
        cycles_per_ms = 100000;      /* assume 100 MHz rather than hang */
        return cycles_per_ms;
    }
    uint64_t ms0 = arch_ticks_ms();
    uint64_t c0 = cpu_rdtsc();
    while (arch_ticks_ms() - ms0 < 50) cpu_relax();
    uint64_t ms = arch_ticks_ms() - ms0;
    uint64_t c1 = cpu_rdtsc();
    cycles_per_ms = ms ? (c1 - c0) / ms : 0;
    if (!cycles_per_ms) cycles_per_ms = 1;
    return cycles_per_ms;
}

bool subsys_restart(int index, stream_t *log) {
    if (index < 0 || index >= table_len) {
        if (log) stream_printf(log, "softboot: no such section\n");
        return false;
    }
    subsys_t *s = &table[index];
    if (s->core || !s->start) {
        if (log) stream_printf(log, "softboot: %s: %s\n", s->id, s->note);
        return false;
    }
    if (busy) {
        if (log) stream_printf(log, "softboot: a restart is already in progress\n");
        return false;
    }

    busy = true;
    table[index].booted = false;
    uint64_t scale = tsc_scale();   /* one-time, paid by the first restart */
    uint64_t t0 = cpu_rdtsc();

    if (s->quiesce) s->quiesce();
    bool ok = s->start();

    uint64_t us = (cpu_rdtsc() - t0) * 1000 / scale;
    stat_restarts[index]++;
    stat_last_us[index] = us;
    stat_last_ok[index] = ok;
    table[index].booted = ok;
    busy = false;
    desktop_sections_changed();

    if (log) {
        stream_printf(log, "softboot: %s %s in %lu us (%lu restarts)\n",
                      s->id, ok ? "restarted" : "FAILED", us, stat_restarts[index]);
    }
    return ok;
}

bool subsys_restart_by_name(const char *id, stream_t *log) {
    if (!id || !*id) return false;
    int i = subsys_find(id);
    if (i < 0) {
        if (log) stream_printf(log, "softboot: unknown section '%s' (try 'softboot list')\n", id);
        return false;
    }
    return subsys_restart(i, log);
}

static bool rolling;

int subsys_rolling_restart(stream_t *log) {
    /* A second tap on "Rolling restart" must not start a second pass: the
     * first loop pumps the desktop, which can deliver another click. */
    if (rolling) {
        if (log) stream_printf(log, "softboot: a rolling restart is already in progress\n");
        return -1;
    }
    rolling = true;
    int failed = 0;
    if (log) stream_printf(log, "softboot: rolling restart of %d sections, one at a time\n", table_len - 1);
    for (int i = 0; i < table_len; i++) {
        if (table[i].core) continue;
        uint64_t ticks0 = arch_ticks_ms();
        uint64_t frames0 = desktop_frames();
        uint64_t px0 = desktop_pixels();

        if (log) stream_printf(log, "  [%s] ...", table[i].id);
        bool ok = subsys_restart(i, NULL);
        if (!ok) failed++;

        /* Keep serving in between: input is scanned and the UI is pumped, so
         * the machine is never "down" for longer than one section's start. */
        for (int k = 0; k < 3; k++) {
            desktop_tick();
            arch_sleep_ms(50);
        }

        uint64_t ticks1 = arch_ticks_ms();
        uint64_t frames1 = desktop_frames();
        uint64_t px1 = desktop_pixels();
        if (log) {
            stream_printf(log, "\r  %-9s %-7s %6lu us   clock +%lu ms   %lu frames, %lu px\n",
                          table[i].id, ok ? "up" : "FAILED",
                          subsys_last_us(i), ticks1 - ticks0,
                          frames1 - frames0, px1 - px0);
        }
    }
    if (log) {
        if (failed)
            stream_printf(log, "softboot: %d section(s) failed\n", failed);
        else
            stream_printf(log, "softboot: all sections back up, no machine reset\n");
    }
    rolling = false;
    return failed;
}

/* ------------------------------------------------------------- selftest */

static bool capture_ok(const char *cmd, const char *needle) {
    pipe_t *pipe = pipe_new(65536);
    if (!pipe) return false;
    stream_t *out = stream_for_pipe(pipe);
    if (!out) { pipe_free(pipe); return false; }
    int rc = shell_exec_line(cmd, stream_null(), out, out);
    size_t n = pipe_len(pipe);
    char buf[512];
    if (n >= sizeof buf) n = sizeof buf - 1;
    pipe_read(pipe, buf, n);
    buf[n] = 0;
    kfree(out);
    pipe_free(pipe);
    return rc == 0 && strstr(buf, needle) != NULL;
}

/* gfx_ready() only says a mode was chosen once; it cannot tell whether the
 * scan-out still reaches the framebuffer.  Write one pixel, read it back and
 * restore it, so a graphics section whose restart lost the LFB is reported
 * FAILED instead of "up". */
static bool gfx_pixels_ok(void) {
    if (!gfx_ready()) return false;
    const gfx_info_t *g = gfx_info();
    if (!g || !g->fb || !g->pitch) return false;
    unsigned bpp = g->bpp / 8;
    if (bpp != 3 && bpp != 4) return false;
    size_t off = ((size_t)3 * g->pitch + 1) * bpp;
    if (off + bpp > g->bytes) return false;
    /* volatile: these are MMIO writes, not cached memory. */
    volatile uint8_t *p = g->fb + off;
    uint8_t save[4];
    for (unsigned i = 0; i < bpp; i++) save[i] = p[i];
    for (unsigned i = 0; i < bpp; i++) p[i] = 0x5A;
    __asm__ volatile("sfence" ::: "memory");   /* order the writes before the read */
    bool ok = p[0] == 0x5A && p[bpp - 1] == 0x5A;
    for (unsigned i = 0; i < bpp; i++) p[i] = save[i];
    return ok;
}

int subsys_selftest(stream_t *log, int *checks) {
    int fails = 0, n = 0;
    for (int i = 0; i < table_len; i++) {
        if (table[i].core) continue;
        n++;
        bool ok = subsys_restart(i, log);
        bool alive = capture_ok("echo alive", "alive");
        bool heap_ok = heap_selfcheck() == 0;
        bool fs_ok = fs_lookup("/etc/motd") != NULL;
        bool gfx_ok = gfx_pixels_ok();
        bool section_ok = ok && alive && heap_ok && fs_ok && gfx_ok;
        if (!section_ok) fails++;
        if (log) {
            stream_printf(log, "  %-9s restart %-4s shell %-4s heap %-4s ramfs %-4s gfx %-4s\n",
                          table[i].id, ok ? "ok" : "FAIL", alive ? "ok" : "FAIL",
                          heap_ok ? "ok" : "FAIL", fs_ok ? "ok" : "FAIL",
                          gfx_ok ? "ok" : "FAIL");
        }
        /* One pump between sections so the caller can watch progress. */
        desktop_tick();
    }
    if (checks) *checks = n;
    return fails;
}
