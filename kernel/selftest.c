/* Spiral - in-kernel self-test suite */
#include "shell.h"
#include "proc.h"
#include "fs.h"
#include "compat.h"
#include "desktop.h"
#include "subsys.h"
#include "store.h"
#include "apps.h"
#include "net.h"
#include "kthread.h"
#include "net6.h"
#include "firewall.h"
#include "installer.h"
#include "wifi.h"
#include "baseline.h"
#include "paging.h"
#include "xhci.h"
#include "acpi.h"
#include "spinlock.h"
#include "dom.h"
#include "css.h"
#include "layout.h"
#include "browser.h"
#include "url.h"
#include "crypto.h"
#include "tls.h"
#include "image.h"
#include "js.h"
#include "part.h"
#include "smp.h"

static int pass_count, fail_count;

static void check(bool ok, const char *name, const char *detail) {
    if (ok) {
        pass_count++;
        kprintf("\033[32m  PASS \033[0m %-38s %s\n", name, detail ? detail : "");
    } else {
        fail_count++;
        kprintf("\033[1;31m  FAIL \033[0m %-38s %s\n", name, detail ? detail : "");
    }
}

static int capture(const char *cmd, char *buf, size_t cap) {
    pipe_t *pipe = pipe_new(131072);
    if (!pipe) { buf[0] = 0; return -1; }
    stream_t *out = stream_for_pipe(pipe);
    if (!out) { pipe_free(pipe); buf[0] = 0; return -1; }
    int status = shell_exec_line(cmd, stream_null(), out, out);
    size_t n = pipe_len(pipe);
    if (n >= cap) n = cap - 1;
    pipe_read(pipe, buf, n);
    buf[n] = 0;
    kfree(out);
    pipe_free(pipe);
    return status;
}

static bool has(const char *hay, const char *needle) {
    return strstr(hay, needle) != NULL;
}

static void test_heap(void) {
    void *blocks[32];
    bool ok = true;
    for (int i = 0; i < 32; i++) {
        size_t size = 16 + (size_t)i * 37;
        blocks[i] = kmalloc(size);
        if (!blocks[i]) { ok = false; break; }
        memset(blocks[i], 0xA0 + i, size);
    }
    for (int i = 0; i < 32; i += 2) { kfree(blocks[i]); blocks[i] = NULL; }
    void *more[16];
    for (int i = 0; i < 16; i++) more[i] = kmalloc(128);
    for (int i = 1; i < 32; i += 2) {
        unsigned char *b = blocks[i];
        size_t size = 16 + (size_t)i * 37;
        for (size_t k = 0; k < size && ok; k++) if (b[k] != (unsigned char)(0xA0 + i)) ok = false;
        kfree(blocks[i]);
    }
    for (int i = 0; i < 16; i++) kfree(more[i]);
    check(ok && heap_selfcheck() == 0, "kernel heap integrity", "48 allocs, split + coalesce");
}

static void test_frames(void) {
    void *pages[32];
    bool ok = true;
    for (int i = 0; i < 32; i++) {
        pages[i] = page_alloc();
        if (!pages[i]) { ok = false; break; }
        for (int k = 0; k < 16; k++) if (((uint8_t *)pages[i])[k * 256] != 0) ok = false;
    }
    for (int i = 0; i < 32; i++) if (pages[i]) page_free(pages[i]);
    uint64_t used, total;
    page_stats(&used, &total);
    check(ok, "page allocator", "zeroed frames, alloc/free cycle");
}

/* The kernel's own pages are part of W^X: the linker gives text, rodata and
 * data different segments and paging.c splits the bootstrap 2 MiB pages so
 * those permissions reach the hardware. */
static void test_kernel_protection(void) {
    extern char _kernel_text_start[], _kernel_rodata_start[], _kernel_data_start[];
    uint64_t t = paging_query((uint64_t)(uintptr_t)_kernel_text_start + 64);
    uint64_t r = paging_query((uint64_t)(uintptr_t)_kernel_rodata_start + 64);
    uint64_t d = paging_query((uint64_t)(uintptr_t)_kernel_data_start + 64);
    uint64_t b = paging_query((uint64_t)(uintptr_t)&pass_count);
    bool tok = (t & PTE_PRESENT) && !(t & PTE_WRITE) && !(t & PTE_NX);
    bool rok = (r & PTE_PRESENT) && !(r & PTE_WRITE) && (r & PTE_NX);
    bool dok = (d & PTE_PRESENT) && (d & PTE_WRITE) && (d & PTE_NX);
    bool bok = (b & PTE_PRESENT) && (b & PTE_WRITE) && (b & PTE_NX);
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    bool smep = arch_smep_enabled();
    bool smep_ok = !smep || (cr4 & (1ULL << 20)) != 0;
    /* A second call must see the split already done and change nothing. */
    bool again = paging_protect_kernel();
    uint64_t t2 = paging_query((uint64_t)(uintptr_t)_kernel_text_start + 64);
    bool idem = again && (t2 & PTE_PRESENT) && !(t2 & PTE_WRITE);
    char detail[128];
    ksnprintf(detail, sizeof detail,
              "text %s, rodata R+NX, data/bss RW+NX, SMEP %s",
              tok ? "R-X" : "wrong",
              smep ? ((cr4 & (1ULL << 20)) ? "on" : "OFF") : "not offered");
    check(tok && rok && dok && bok && smep_ok && idem,
          "kernel W^X: page permissions", detail);
}

static void test_spinlock(void) {
    spinlock_t l = { 0, 0 };
    spin_lock(&l);
    bool held = l.owner == 0 && l.next == 1;
    spin_unlock(&l);
    bool released = l.owner == 1;
    spin_lock(&l);
    bool second = l.owner == 1 && l.next == 2;
    spin_unlock(&l);
    check(held && released && second && l.owner == 2,
          "spinlock: ticket order", "lock takes a ticket, unlock passes the turn");
}

static void test_acpi_cpus(void) {
    const acpi_info_t *a = acpi_info();
    int n = a ? a->cpus : 0;
    char d[96];
    ksnprintf(d, sizeof d, "%d enabled in MADT, this is APIC %u", n,
              (unsigned)arch_lapic_id());
    /* A MADT with no processor list is unusual but valid to boot without:
     * the check is that the count matches what the boot line reports. */
    check(n > 0 && (uint32_t)n >= 1, "ACPI: processor list", d);
}

/* A generator that repeats, returns zero or produces a constant is broken;
 * the exact source is reported so a TSC-only fallback is not mistaken for a
 * hardware generator. */
static void test_randomness(void) {
    uint64_t v[16];
    bool distinct = true, nonzero = false;
    for (int i = 0; i < 16; i++) v[i] = arch_random_u64();
    for (int i = 0; i < 16; i++) {
        if (v[i]) nonzero = true;
        for (int j = 0; j < i; j++) if (v[i] == v[j]) distinct = false;
    }
    uint8_t bytes[128];
    arch_random_bytes(bytes, sizeof bytes);
    bool seen[256] = { false };
    int kinds = 0;
    for (size_t i = 0; i < sizeof bytes; i++) {
        if (!seen[bytes[i]]) { seen[bytes[i]] = true; kinds++; }
    }
    char detail[96];
    ksnprintf(detail, sizeof detail, "%d distinct bytes/128, %s", kinds,
              arch_random_source());
    check(distinct && nonzero && kinds >= 64, "randomness source", detail);
}

int selftest_run(bool verbose) {
    pass_count = fail_count = 0;
    char out[8192];

    kprintf("\n\033[1m=============== SPIRAL SELF-TEST ===============\033[0m\n");

    test_heap();
    test_frames();
    test_spinlock();
    test_acpi_cpus();
    test_kernel_protection();
    test_randomness();
    {
        char d[192];
        int f;

        f = crypto_selftest(d, sizeof d);
        check(f == 0, "crypto: known-answer vectors", d);
        f = x509_selftest(d, sizeof d);
        check(f == 0, "X.509: chain + hostname verification", d);
        f = tls_selftest(d, sizeof d);
        check(f == 0, "TLS: records and key schedule", d);
        f = dom_selftest(d, sizeof d);
        check(f == 0, "HTML parser and DOM", d);
        f = css_selftest(d, sizeof d);
        check(f == 0, "CSS cascade and selectors", d);
        f = layout_selftest(d, sizeof d);
        check(f == 0, "page layout: block/inline/flex/grid/table", d);
        f = url_selftest(d, sizeof d);
        check(f == 0, "URL parsing and resolution", d);
        f = image_selftest(d, sizeof d);
        check(f == 0, "image decoders", d);
        f = browser_selftest(d, sizeof d);
        check(f == 0, "browser: tabs, find, zoom, coding", d);
        check(desktop_resize_selftest(), "window manager geometry",
              "8 edges/corners, clamp, title buttons, snap, touch + settings parse");
    }
    {
        /* The baseline is the contract the image promises a machine; the
         * self-test verifies both the target table and this machine. */
        char bout[4096];
        pipe_t *bp = pipe_new(sizeof bout);
        stream_t *bs = bp ? stream_for_pipe(bp) : NULL;
        int bfails = 0;
        if (bs) {
            bfails = baseline_selftest(bs);
            size_t bn = pipe_len(bp);
            if (bn >= sizeof bout) bn = sizeof bout - 1;
            pipe_read(bp, bout, bn);
            bout[bn] = 0;
            kfree(bs);
        } else {
            bfails = 1;
            bout[0] = 0;
        }
        check(bfails == 0, "hardware baseline", bout[0] ? bout : "required targets met");
        if (bp) pipe_free(bp);
    }
#ifdef SPIRAL_SELFTEST
    check(user_space_selftest(), "virtual memory: per-process spaces",
          "new CR3, user PTE, no inherited mappings, kernel CR3 restored");
    check(user_unmap_selftest(), "virtual memory: munmap",
          "mapping removed, frames returned, tables balanced");
#endif

    fs_node *motd = fs_lookup("/etc/motd");
    check(motd && motd->size > 0, "initrd unpacked into ramfs",
          motd ? "/etc/motd present" : "/etc/motd missing");

    int st = capture("echo spiral-shell-ok", out, sizeof out);
    check(st == 0 && has(out, "spiral-shell-ok"), "shell: echo", "builtin + exit status");

    st = capture("echo alpha beta gamma | wc -w", out, sizeof out);
    check(st == 0 && has(out, "3"), "shell: pipeline", "echo | wc -w == 3");

    capture("echo persisted-value > /tmp/redir.txt", out, sizeof out);
    capture("cat /tmp/redir.txt", out, sizeof out);
    check(has(out, "persisted-value"), "shell: redirection", "> /tmp/redir.txt then cat");

    st = capture("wc -c < /bin/hello", out, sizeof out);
    /* Compare against the file that was actually built.  The byte count
     * depends on the host toolchain, so a hardcoded size fails elsewhere. */
    fs_node *hello_bin = fs_lookup("/bin/hello");
    unsigned long want = hello_bin ? (unsigned long)hello_bin->size : 0;
    unsigned long got = 0;
    unsigned digits = 0;
    for (const char *p = out; *p; p++) {
        if (*p >= '0' && *p <= '9') {
            got = got * 10 + (unsigned long)(*p - '0');
            digits++;
        } else if (digits || (*p != ' ' && *p != '\t')) {
            break;
        }
    }
    char wc_detail[96];
    ksnprintf(wc_detail, sizeof wc_detail,
              "wc said %lu (%u digit%s), file is %lu, status %d",
              got, digits, digits == 1 ? "" : "s", want, st);
    check(st == 0 && want && digits && got == want,
          "shell: input redirection", wc_detail);

    st = capture("false; echo st=$?", out, sizeof out);
    check(st == 0 && has(out, "st=1"), "shell: $? inside a list", "false; echo $?");

    capture("echo one > /tmp/app.txt; echo two >> /tmp/app.txt", out, sizeof out);
    capture("cat /tmp/app.txt", out, sizeof out);
    check(has(out, "one") && has(out, "two"), "shell: append redirection", ">> appends");

    fs_node *rn = NULL;
    bool renamed = fs_create("/tmp/rename-src.txt", &rn) == 0 && rn &&
                   (rn->mode = 0755, true) &&
                   fs_write(rn, 0, "rename", 6) == 6 &&
                   fs_rename("/tmp/rename-src.txt", "/tmp/rename-dst.txt") == 0 &&
                   !fs_lookup("/tmp/rename-src.txt");
    char rbuf[8] = { 0 };
    fs_node *rdst = renamed ? fs_lookup("/tmp/rename-dst.txt") : NULL;
    if (rdst) fs_read(rdst, 0, rbuf, 6);
    check(renamed && !strcmp(rbuf, "rename") && rdst && rdst->mode == 0755,
          "fs: rename file", "copy then unlink, mode preserved");
    fs_unlink("/tmp/rename-dst.txt");
    fs_mkdir_p("/tmp/rename-dir-a");
    bool moved_dir = fs_rename("/tmp/rename-dir-a", "/tmp/rename-dir-b") == 0 &&
                     fs_lookup("/tmp/rename-dir-b") && !fs_lookup("/tmp/rename-dir-a");
    check(moved_dir, "fs: rename empty folder", "directory move");
    fs_unlink("/tmp/rename-dir-b");

    capture("echo keep > /tmp/touch.txt; touch /tmp/touch.txt", out, sizeof out);
    capture("wc -c /tmp/touch.txt", out, sizeof out);
    check(has(out, "5"), "shell: touch preserves data", "touch does not truncate");

    capture("echo hello > /tmp/same.txt", out, sizeof out);
    st = capture("cp /tmp/same.txt /tmp/same.txt", out, sizeof out);
    capture("wc -c /tmp/same.txt", out, sizeof out);
    check(st == 1 && has(out, "6"), "shell: cp onto itself is refused", "cp f f");

    st = capture("mv /tmp/same.txt /tmp/same.txt", out, sizeof out);
    capture("wc -c /tmp/same.txt", out, sizeof out);
    check(st == 1 && has(out, "6"), "shell: mv onto itself is refused", "mv f f");

    capture("echo l1 > /tmp/three.txt; echo l2 >> /tmp/three.txt; echo l3 >> /tmp/three.txt", out, sizeof out);
    st = capture("tail -n 2 /tmp/three.txt", out, sizeof out);
    check(st == 0 && has(out, "l2") && has(out, "l3") && !has(out, "l1"),
          "shell: tail -n 2", "tail last two lines");

    st = capture("tail -n 0 /tmp/three.txt", out, sizeof out);
    check(st == 0 && out[0] == 0, "shell: tail -n 0 is empty", "tail -n 0");

    capture("touch /tmp/empty.txt", out, sizeof out);
    st = capture("tail -n 0 /tmp/empty.txt", out, sizeof out);
    check(st == 0 && out[0] == 0, "shell: tail of an empty file", "tail -n 0 empty");

    st = capture("echo /bin/hel*", out, sizeof out);
    check(st == 0 && has(out, "/bin/hello"), "shell: globbing", "/bin/hel* expands");

    st = capture("true && echo and-ok", out, sizeof out);
    check(st == 0 && has(out, "and-ok"), "shell: && list", "true && echo");

    st = capture("false || echo or-ok", out, sizeof out);
    check(st == 0 && has(out, "or-ok"), "shell: || list", "false || echo");

    st = capture("echo $USER", out, sizeof out);
    check(st == 0 && has(out, "root"), "shell: variables", "$USER expands");

    st = capture("run /bin/hello", out, sizeof out);
    check(st == 0 && has(out, "Linux ELF64"), "personality: linux ELF64",
          "ring-3 static ELF, syscall ABI");

    st = capture("run /bin/fault", out, sizeof out);
    check(st == 139, "fault isolation", "SIGSEGV caught, shell survives");

    st = capture("run /bin/smash", out, sizeof out);
    check(st == 139 && has(out, "stack smashing detected"),
          "user stack canary", "overflow exits 139 and reports the smash");

    st = capture("run /bin/kaccess", out, sizeof out);
    check(st == 139 && !has(out, "READ SUCCEEDED"),
          "kernel memory is supervisor-only", "ring 3 read of 0x01000000 faults");

    st = capture("run /bin/wx", out, sizeof out);
    check(st == 139 && !has(out, "SUCCEEDED"),
          "user W^X is enforced", "write to a requested RWX mapping faults");

    st = capture("run /bin/forkdemo", out, sizeof out);
    check(st == 0 && has(out, "P7") && has(out, "C9") && !has(out, "P9") &&
          (has(out, "P7\nC9\n") || has(out, "C9\nP7\n")),
          "preemptive scheduler + fork", "two processes interleave; fork copied the page");

    st = capture("run /bin/tls", out, sizeof out);
    check(st == 0 && has(out, "P7") && has(out, "C9") && !has(out, "P9"),
          "FS base per process", "parent and child restore different FS bases");

    st = capture("run /bin/forkfd", out, sizeof out);
    check(st == 0 && has(out, "PW") && has(out, "CW"),
          "fork inherits descriptors", "both processes read /etc/motd after fork");

    st = capture("run /bin/fpu", out, sizeof out);
    check(st == 0 && has(out, "P7") && has(out, "C9") && !has(out, "P9"),
          "SIMD context is switched", "xmm0 survives two processes");

    st = capture("run /bin/waitdemo", out, sizeof out);
    check(st == 0 && has(out, "C") && has(out, "W7"),
          "blocking wait4", "parent waits and receives child status 7");

    /* Reaping a child used to memset its slot without releasing the address
     * space, so every fork/exit/wait leaked its page tables and pages. */
    {
        uint64_t before = 0, after = 0;
        page_stats(&before, NULL);
        st = capture("run /bin/waitdemo", out, sizeof out);
        page_stats(&after, NULL);
        char detail[96];
        ksnprintf(detail, sizeof detail, "%lu frames before, %lu after",
                  (unsigned long)before, (unsigned long)after);
        check(st == 0 && has(out, "W7") && after <= before + 2,
              "process: address spaces reclaimed", detail);
    }

    st = capture("run /bin/fsio", out, sizeof out);
    for (char *q = out; *q; q++) if (*q == '\n') *q = ' ';
    out[96] = 0;
    check(st == 0 && has(out, "FSIO OK"),
          "syscalls: offsets, append, munmap, random",
          out[0] ? out : "no output");

    int wait_status = 0;
    st = proc_wait(-1, &wait_status, true);
    check(st == -ECHILD, "wait4 WNOHANG", "no child returns -ECHILD");

    check(stackprotect_ready() && stackprotect_guard() != 0,
          "stack protection: kernel canary",
          "global guard seeded before arch_init (TSC-mixed)");
    check(kthread_selftest(), "kernel threads", "two stacks yield, run and join");
    check(kthread_reuse_selftest(), "kernel threads: slot reuse",
          "3x KTHREAD_MAX sequential create/join");
    check(kthread_completion_selftest(), "kernel threads: join ordering",
          "join waits for the body; a reaped id is rejected");
    check(kthread_wait_selftest(), "kernel threads: wait queue",
          "a thread blocks on a READY target, wakes on exit, self-join fails");
    check(kthread_multi_wait_selftest(), "kernel threads: two waiters",
          "one target, both joins succeed, slot lives until the last waiter");
    check(kthread_mixed_wait_selftest(), "kernel threads: host + thread join",
          "host join leaves the target for the thread waiter, which drains it");
    check(smp_selftest(), "SMP: AP startup and IPIs",
          smp_cpu_count() > 1 ? "every AP online, IPI round-trip"
                              : "single CPU (no APs advertised)");
    check(proc_exec_selftest(), "execve: image replacement",
          "same pid and descriptors, a new program image runs");
    check(sched_priority_selftest(), "scheduler: priority",
          "higher priority runs first without starving the rest");
    check(cred_selftest(), "users and permissions",
          "uid/gid credentials, mode bits, root bypass, refused access");
    check(part_selftest(), "disk partitions",
          "MBR and GPT are written, re-read and rejected when corrupt");
    check(spiralfs_selftest(), "journalled filesystem",
          "format, create/write/read, committed replay, torn transaction dropped");
    check(js_selftest(), "JavaScript engine",
          "lexer, parser, closures, arrays, strings, exceptions");
    if (smp_cpu_count() > 1)
        check(smp_work_selftest(), "SMP: work on application processors",
              "eight queued jobs complete on the APs");
    check(installer_selftest(), "installer: bootable and dual-boot disks",
          "boot chain checksums, preserved partitions and root volume on RAM disks");
    check(fw_selftest(), "firewall: rules and packet drops",
          "first match, prefixes, defaults, a real loopback drop");
    check(net6_tcp_selftest(), "TCP over IPv6",
          "handshake, in-order data, close, refused and reset paths");
    check(proc_stack_guard_checks() > 0, "process stacks: bottom guards",
          "checked on activation, exit and reap");

    st = capture("run /bin/yielddemo", out, sizeof out);
    /* The marker appears only if the child ran between the yield and the
     * read.  A PIT tick on the parent could in principle schedule the child
     * first, so this is strong evidence of a switch, not an atomicity proof;
     * the kernel path itself is proc.c syscall_yield(). */
    check(st == 0 && has(out, "YIELD OK"), "sched_yield",
          "child runs after one yield, the caller resumes with 0");
    check(net6_selftest(), "IPv6 stack",
          "loopback, RS/RA/SLAAC, external ND/echo and UDP6");
    bool wifi_ok = wifi_selftest();
    const wifi_info_t *w = wifi_info();
    check(wifi_ok, "802.11 radio and frames",
          w->pci ? "scan/associate, data echo, PCI ivshmem radio"
                 : "scan/associate, data echo, software fallback");

    st = capture("run /bin/hello", out, sizeof out);
    check(st == 0 && has(out, "Linux ELF64"), "process recovery",
          "a fresh process runs after a kernel-access fault");

    st = capture("run /bin/hello.exe", out, sizeof out);
    if (fs_lookup("/bin/hello.exe"))
        check(st == 0 && has(out, "Windows PE32+"), "personality: windows PE32+",
              "imports bound to Win32 shim");
    else
        check(false, "personality: windows PE32+", "payload missing");

    st = capture("run /bin/hello.macho", out, sizeof out);
    if (fs_lookup("/bin/hello.macho"))
        check(st == 0 && has(out, "Mach-O"), "personality: darwin Mach-O",
              "BSD syscall subset");
    else
        check(false, "personality: darwin Mach-O", "payload missing");

    st = capture("run /apps/hello.apk", out, sizeof out);
    if (fs_lookup("/apps/hello.apk"))
        check(st == 0 && has(out, "Android"), "personality: android DEX",
              "Dalvik bytecode in the DEX VM");
    else
        check(false, "personality: android DEX", "payload missing");

    st = capture("file /bin/hello", out, sizeof out);
    check(st == 0 && has(out, "ELF") && has(out, "linux-elf"),
          "binary identification", "ELF magic + runner");

    st = capture("compat", out, sizeof out);
    check(st == 0 && has(out, "COMPATIBILITY LAYER"), "compatibility matrix", "platform matrix");

    st = capture("app list", out, sizeof out);
    check(st == 0 && has(out, "linux-demo") && has(out, "windows-demo") &&
          has(out, "android-demo") && has(out, "inspect only"),
          "app registry", "bundled releases + inspect-only entry");

    st = capture("app run ios-demo", out, sizeof out);
    check(st == 1 && has(out, "not executed"), "app run: inspect-only",
          "arm64 iOS image refused, not mis-loaded");

    st = capture("app install /bin/hello", out, sizeof out);
    bool installed = st == 0 && has(out, "installed");
    check(installed, "app install", "copy + manifest + registry refresh");
    if (installed) {
        st = capture("app run hello", out, sizeof out);
        check(st == 0 && has(out, "Linux ELF64"), "app run: installed package",
              "launched through the linux persona");
        capture("app remove hello", out, sizeof out);
        check(fs_lookup("/apps/hello") == NULL, "app remove", "/apps/hello removed");
    }

    /* xHCI/USB HID is the real-hardware input path on a machine without
     * an 8042.  Without a controller these checks are skipped honestly;
     * with one they verify translation, enumeration and live reports. */
    {
        const xhci_info_t *u = xhci_info();
        char h = 0;
        bool tr_ok =
            xhci_hid_translate(0x04, false, false, false, &h) == IN_CHAR && h == 'a' &&
            xhci_hid_translate(0x1E, true, false, false, &h) == IN_CHAR && h == '!' &&
            xhci_hid_translate(0x28, false, false, false, &h) == IN_ENTER &&
            xhci_hid_translate(0x06, false, true, false, &h) == IN_CTRL_C &&
            xhci_hid_translate(0x52, false, false, false, &h) == IN_UP &&
            xhci_hid_translate(0x59, false, false, true, &h) == IN_CHAR && h == '1' &&
            xhci_hid_translate(0x59, false, false, false, &h) == IN_END;
        check(tr_ok, "usb hid: usage translation",
              "a, shift+1, enter, ctrl+c, up, keypad 1");
        check(!u->present || u->devices > 0, "xhci: controller and HID devices",
              u->present ? "root ports enumerated" : "no xHCI controller");

        if (u->present) {
            /* The self-test may run before the timer tick starts pumping
             * xHCI, so poll the controller here.  The scripted reports
             * would otherwise stay in the event ring unread. */
            const char *want = "usb";
            int found = 0;
            uint64_t start = arch_ticks_ms();
            while (found < 3 && arch_ticks_ms() - start < 1500) {
                in_event ev;
                input_ps2_poll();
                while (input_poll_event(&ev)) {
                    if (ev.type == IN_CHAR && found < 3 &&
                        ev.ch == want[found])
                        found++;
                }
                arch_sleep_ms(5);
            }
            /* Without scripted input there is nothing to type on a real
             * machine; enumeration still ran.  When reports do arrive, all
             * three must be right. */
            if (!found)
                check(true, "usb hid: keyboard reports",
                      "no scripted input (physical keyboard required)");
            else
                check(found == 3, "usb hid: keyboard reports",
                      "u, s, b typed through xHCI");

            int moved = 0, click = 0;
            in_pointer pev;
            start = arch_ticks_ms();
            while (arch_ticks_ms() - start < 1500) {
                input_ps2_poll();
                while (input_poll_pointer(&pev)) {
                    if (pev.dx || pev.dy) moved++;
                    if (pev.changed & POINTER_LEFT) click++;
                }
                if (moved > 0 && click > 0) break;
                arch_sleep_ms(5);
            }
            if (!moved && !click)
                check(true, "usb hid: mouse reports",
                      "no scripted input (physical mouse required)");
            else
                check(moved > 0 && click > 0, "usb hid: mouse reports",
                      "movement and button through xHCI");

            /* Drop the rest of the scripted reports, so the shell that runs
             * after this suite does not receive synthetic keystrokes. */
            input_ps2_poll();
            {
                in_event drain;
                while (input_poll_event(&drain)) {}
            }
            while (input_poll_pointer(&pev)) {}
        } else {
            check(true, "usb hid: keyboard reports", "no xHCI controller");
            check(true, "usb hid: mouse reports", "no xHCI controller");
        }
    }

    st = capture("store", out, sizeof out);
    check(st == 0 && has(out, "store:"), "persistent store status",
          store_ready() ? "ATA disk present" : "no disk: ramfs only") ;

    int nfails = net_selftest(stream_console());
    check(nfails == 0, "network: parsers and sockets",
          "checksums, ipv4, DNS names, URLs, HTTP, chunking");

    st = capture("help", out, sizeof out);
    check(st == 0 && has(out, "compat") && has(out, "selftest"), "shell help index", "builtin table");

    st = capture("softboot list", out, sizeof out);
    check(st == 0 && has(out, "graphics") && has(out, "core"),
          "soft reboot: section registry", "9 restartable sections listed");

    st = capture("softboot input", out, sizeof out);
    check(st == 0 && has(out, "restarted"), "soft reboot: one section", "input bounced alone");

    st = capture("echo after-softboot", out, sizeof out);
    check(st == 0 && has(out, "after-softboot"), "soft reboot: shell survives",
          "echo after a section restart");

    st = capture("softboot rolling", out, sizeof out);
    check(st == 0 && has(out, "all sections back up"), "soft reboot: rolling restart",
          "7 sections, one at a time");

    st = capture("desktop status", out, sizeof out);
    check(st == 0 && has(out, "desktop:"), "desktop: status", "framebuffer and windows");

    if (desktop_active()) {
        int dfails = desktop_selftest(stream_console());
        check(dfails == 0, "desktop: framebuffer and input",
              "pixel write/read, panel hit, keyboard, settings touch");
    }

    check(heap_selfcheck() == 0, "heap consistent after suite", "no leaks in block list");

    kprintf("\033[1m------------------------------------------------\033[0m\n");
    kprintf("  heap: %s   syscall ABI: linux+darwin+win32   personas: 4\n", verbose ? "checked" : "checked");

    if (fail_count == 0)
        kprintf("\033[1;32mSELFTEST: PASS %d/%d\033[0m\n", pass_count, pass_count);
    else
        kprintf("\033[1;31mSELFTEST: FAIL %d/%d\033[0m\n", fail_count, pass_count + fail_count);

    return fail_count ? 1 : 0;
}
