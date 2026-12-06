/*
 * Spiral - the first-party virtual machine
 *
 * QEMU is no longer needed to boot, test or use Spiral.  This program loads
 * the same Multiboot 2 image QEMU/GRUB loads, starts it in 32-bit protected
 * mode under Linux KVM, and provides the machine the kernel discovers:
 *
 *   * 8259 PIC + 8254 PIT (KVM's in-kernel irqchip), so IRQ0 is the clock
 *   * 16550 COM1 on the host's terminal, for console and shell input
 *   * ACPI RSDP/FADT/MADT tables with an S5 power register
 *   * a PCI bus with a host bridge, an ISA bridge and optional devices
 *   * an optional IDE disk backed by a host file (primary channel)
 *   * an optional ivshmem BAR backed by a shared host file, so the same
 *     802.11 test radio the kernel already has works without QEMU
 *
 * It is a Multiboot 2 loader, not a hardware emulator: the kernel still
 * discovers everything through the normal CPUID/ACPI/PCI interfaces, so the
 * image that boots here is the image that boots on a physical machine.
 *
 * Build:  cc -O2 -Wall -Wextra -o build/spiral-vm tools/spiral-vm.c
 * Use:    build/spiral-vm -kernel build/spiral.elf -m 256M
 *         build/spiral-vm -kernel build/spiral.elf -drive file=disk.img,if=ide
 *         build/spiral-vm -kernel build/spiral.elf --ivshmem /tmp/wifi.shm
 *
 * Exit status: the guest's test-exit code (0 = pass), 0 for an ACPI poweroff,
 * 124 on timeout, 1 on a machine fault.  A normal boot leaves the serial
 * console interactive until the guest powers off or the host interrupts it.
 */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <signal.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <termios.h>
#include <unistd.h>

/* --------------------------------------------------------------- constants */

#define DEFAULT_RAM_MIB 256
#define MAX_RAM_MIB     4048    /* RAM ends at the Bochs LFB BAR (0xFD000000) */
#define MB2_ADDR        0x7000u
#define MB2_MAX         65536u

#define RSDP_ADDR 0x9000u
#define RSDT_ADDR 0x9100u
#define XSDT_ADDR 0x9200u
#define FADT_ADDR 0x9300u
#define DSDT_ADDR 0x9400u
#define MADT_ADDR 0x9500u
#define MCFG_ADDR 0x9600u
#define ECAM_BASE 0xE0000000u
#define ECAM_SIZE 0x100000u

#define PM1A_CNT_PORT 0x604u
#define PM1A_CNT_ALT  0x608u
#define IVSHMEM_PHYS  0xFEBF0000u
#define IVSHMEM_SIZE  0x100000u

#define TEST_EXIT_PORT 0xF4u

/* Bochs/QEMU-compatible VBE display: a 1234:1111 PCI function with a
 * 16 MiB linear framebuffer and the DISPI index/data ports.  The kernel's
 * graphics section programs a mode through those ports and treats the BAR as
 * plain memory, so the framebuffer is registered as a KVM memory slot. */
#define BOCHS_LFB_PHYS 0xFD000000ULL
#define BOCHS_LFB_SIZE (16u << 20)
#define VBE_INDEX_PORT 0x1CEu
#define VBE_DATA_PORT  0x1CFu

static uint16_t vbe_index, vbe_xres = 1024, vbe_yres = 768, vbe_bpp = 32;
static uint16_t vbe_virt_w = 1024, vbe_virt_h = 768, vbe_xoff, vbe_yoff;
static uint16_t vbe_enable;
static void *lfb_mem;

static uint16_t vbe_get(uint16_t index) {
    switch (index) {
    case 0x0: return 0xB0C0;             /* Bochs VBE id */
    case 0x1: return vbe_xres;
    case 0x2: return vbe_yres;
    case 0x3: return vbe_bpp;
    case 0x4: return vbe_enable;
    case 0x5: return 0;                  /* bank */
    case 0x6: return vbe_virt_w;
    case 0x7: return vbe_virt_h;
    case 0x8: return vbe_xoff;
    case 0x9: return vbe_yoff;
    default: return 0;
    }
}

static void vbe_set(uint16_t index, uint16_t value) {
    switch (index) {
    case 0x1: vbe_xres = value; break;
    case 0x2: vbe_yres = value; break;
    case 0x3: vbe_bpp = value; break;
    case 0x4: vbe_enable = value; break;
    case 0x6: vbe_virt_w = value; break;
    case 0x7: vbe_virt_h = value; break;
    case 0x8: vbe_xoff = value; break;
    case 0x9: vbe_yoff = value; break;
    default: break;
    }
}

/* Minimal 8042 controller.  The kernel's PS/2 init asks for the controller
 * config, writes it back, then talks to the auxiliary (mouse) port: it waits
 * for an ACK after every command.  A controller that never answers makes
 * `ps2_wait_read` spin 100,000 port reads per byte, which is minutes of
 * emulated time; answering the handshake also lets the mouse and keyboard
 * section restart cleanly. */
#define PS2Q 32
static struct { uint8_t v, aux; } ps2q[PS2Q];
static unsigned ps2q_head, ps2q_tail;
static uint8_t ps2_cfg = 0x03;      /* both clocks on, IRQ1+IRQ12 enabled */
static int ps2_cfg_pending, ps2_aux_pending, ps2_rate_pending;
static unsigned long io_exits, mmio_exits, hlt_exits, kvm_runs;
static uint64_t vm_start_ms;
static uint64_t last_activity;      /* last console byte in or out */
static uint64_t now_ms(void);

static void ps2_push(uint8_t v, int aux) {
    unsigned next = (ps2q_tail + 1) % PS2Q;
    if (next == ps2q_head) return;
    ps2q[ps2q_tail].v = v;
    ps2q[ps2q_tail].aux = (uint8_t)(aux != 0);
    ps2q_tail = next;
}

static int ps2_pop(uint8_t *aux) {
    if (ps2q_head == ps2q_tail) return -1;
    uint8_t v = ps2q[ps2q_head].v;
    if (aux) *aux = ps2q[ps2q_head].aux;
    ps2q_head = (ps2q_head + 1) % PS2Q;
    return (int)v;
}

static uint32_t ps2_status(void) {
    if (ps2q_head == ps2q_tail) return 0;
    return 0x01u | (ps2q[ps2q_head].aux ? 0x20u : 0);
}

static void ps2_out(uint16_t port, uint8_t b) {
    if (port == 0x64) {
        switch (b) {
        case 0x20: ps2_push(ps2_cfg, 0); break;       /* read config */
        case 0x60: ps2_cfg_pending = 1; break;        /* write config */
        case 0xD4: ps2_aux_pending = 1; break;        /* next byte is aux */
        default: break;
        }
        return;
    }

    if (ps2_cfg_pending) {
        ps2_cfg = b;
        ps2_cfg_pending = 0;
        return;
    }
    if (ps2_aux_pending) {
        ps2_aux_pending = 0;
        if (ps2_rate_pending) {
            ps2_rate_pending = 0;
            ps2_push(0xFA, 1);
            return;
        }
        switch (b) {
        case 0xF2:                                    /* get id */
            ps2_push(0xFA, 1);
            ps2_push(0x00, 1);                         /* standard mouse */
            break;
        case 0xF3: case 0xE8:                          /* one rate byte */
            ps2_rate_pending = 1;
            ps2_push(0xFA, 1);
            break;
        default:
            ps2_push(0xFA, 1);
            break;
        }
        return;
    }

    /* Keyboard commands (the echo probe is 0xEE). */
    ps2_push(b == 0xEE ? 0xEE : 0xFA, 0);
}
#define ATA_PRIMARY    0x1F0u
#define ATA_PRIMARY_CTL 0x3F6u
#define ATA_SECONDARY  0x170u
#define ATA_SECONDARY_CTL 0x376u

#define ATA_BUF_SECTORS 128
#define ATA_BUF_BYTES   (ATA_BUF_SECTORS * 512)

/* ------------------------------------------------------------------- state */

static uint8_t *ram;
static uint64_t ram_size;
static uint64_t ram_mib = DEFAULT_RAM_MIB;

static int kvm_fd = -1;
static int vm_fd = -1;
struct vcpu {
    int id;
    int fd;
    struct kvm_run *run;
    pthread_t thread;
};
static struct vcpu vcpu_tab[8];
static int ncpu = 1;
static pthread_mutex_t dev_lock = PTHREAD_MUTEX_INITIALIZER;
/* Each vCPU thread programs these for itself; vCPU 0 also uses them on the
 * main thread, which is why they are thread-local rather than per-VM. */
static __thread int vcpu_fd = -1;
static __thread struct kvm_run *run;
static __thread int cur_id;

static volatile sig_atomic_t stop;
static int exit_code;
static unsigned timeout_sec;          /* 0 = never time out (interactive) */

static uint8_t serial_rx[4096];
static unsigned serial_rx_head, serial_rx_tail;
static bool stdin_eof;
static bool stdin_is_tty;
static struct termios saved_termios;

static bool ivshmem_on;
static char ivshmem_path[4096];
static uint8_t *ivshmem_map;

static int disk_fd = -1;
static uint64_t disk_sectors;
static char disk_path[4096];

/* --boot-disk: start from the disk's MBR in 16-bit real mode instead of
 * loading a Multiboot image.  The boot chain is then exercised exactly as
 * firmware would: BIOS interrupts, A20, protected-mode entry and the jump
 * into the kernel. */
static bool boot_from_disk;

/* ------------------------------------------------------------- small utils */

static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("spiral-vm: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void *xmalloc(size_t n) {
    void *p = calloc(1, n);
    if (!p) die("out of memory (%lu bytes)", (unsigned long)n);
    return p;
}

static void wr16(void *p, uint16_t v) { memcpy(p, &v, sizeof v); }
static void wr32(void *p, uint32_t v) { memcpy(p, &v, sizeof v); }
static void wr64(void *p, uint64_t v) { memcpy(p, &v, sizeof v); }

static inline void cpu_relax(void) { __asm__ volatile("pause" ::: "memory"); }

/* ------------------------------------------------------------- command line */

static void usage(FILE *out) {
    fprintf(out,
        "usage: spiral-vm [options] -kernel <multiboot.elf>\n"
        "       spiral-vm --boot-disk FILE [options]\n"
        "\n"
        "  -kernel FILE          Multiboot 2 image (also accepted positionally)\n"
        "  --boot-disk FILE      boot the disk's MBR in real mode instead\n"
        "  -m N[KMG]             guest RAM (default 256 MiB)\n"
        "  --ram N               guest RAM in MiB\n"
        "  -serial stdio         serial console (none is rejected)\n"
        "  -display none         accepted for script compatibility\n"
        "  -no-reboot            accepted for script compatibility\n"
        "  -nic MODEL            accepted; no Ethernet model is attached\n"
        "  -object memory-backend-file,...,mem-path=FILE,size=1M\n"
        "  -device ivshmem-plain,memdev=ID    enable the 802.11 test radio\n"
        "  --ivshmem FILE        the same shared-memory radio, directly\n"
        "  -drive file=FILE,if=ide           attach an IDE disk (primary)\n"
        "  --disk FILE           attach the same disk\n"
        "  --timeout SEC         stop an idle guest (0 disables, default 0)\n"
        "  -smp N                 vCPUs to create (1..8, default 1)\n"
        "  --usb-keys             type \"usb\\n\" on the xHCI HID keyboard\n"
        "  --check-kvm           exit 0 only if a guest can actually boot\n"
        "  Ctrl-A X              quit the host console\n"
        "  --help                this text\n");
}

static uint64_t parse_size(const char *s) {
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (!end || end == s) return 0;
    while (*end == ' ') end++;
    switch (*end) {
    case 'k': case 'K': v *= 1024ULL; break;
    case 'm': case 'M': v *= 1024ULL * 1024ULL; break;
    case 'g': case 'G': v *= 1024ULL * 1024ULL * 1024ULL; break;
    default: break;
    }
    return v;
}

static void set_disk(const char *path) {
    if (strlen(path) >= sizeof disk_path) die("disk path too long");
    strncpy(disk_path, path, sizeof disk_path - 1);
}

static void set_boot_disk(const char *path) {
    set_disk(path);
    boot_from_disk = true;
}

static void parse_drive(const char *arg) {
    const char *file = strstr(arg, "file=");
    if (!file) return;
    file += 5;
    char buf[4096];
    size_t n = 0;
    while (file[n] && file[n] != ',' && n + 1 < sizeof buf) {
        buf[n] = file[n];
        n++;
    }
    buf[n] = 0;
    if (n) set_disk(buf);
}

static void parse_object(const char *arg) {
    const char *p = strstr(arg, "mem-path=");
    if (!p) return;
    p += 9;
    char buf[4096];
    size_t n = 0;
    while (p[n] && p[n] != ',' && n + 1 < sizeof buf) {
        buf[n] = p[n];
        n++;
    }
    buf[n] = 0;
    if (n) {
        strncpy(ivshmem_path, buf, sizeof ivshmem_path - 1);
        ivshmem_on = true;
    }
}

/* -------------------------------------------------------------- guest memory */

static void ram_alloc(void) {
    if (ram_mib < 32 || ram_mib > MAX_RAM_MIB)
        die("RAM %lu MiB is outside 32..%u MiB", (unsigned long)ram_mib,
            MAX_RAM_MIB);
    ram_size = ram_mib * 1024ULL * 1024ULL;
    ram = mmap(NULL, ram_size, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (ram == MAP_FAILED) die("cannot map %lu MiB of guest RAM: %s",
                               (unsigned long)ram_mib, strerror(errno));
    memset(ram, 0, ram_size);
}

static void load_elf(const char *path, uint32_t *entry) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) die("cannot open %s: %s", path, strerror(errno));
    struct stat st;
    if (fstat(fd, &st) < 0) die("cannot stat %s: %s", path, strerror(errno));
    if (st.st_size < (off_t)sizeof(Elf32_Ehdr) || st.st_size > 64 * 1024 * 1024)
        die("%s is not a plausible Multiboot image", path);

    uint8_t *file = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (file == MAP_FAILED) die("cannot map %s: %s", path, strerror(errno));

    const Elf32_Ehdr *eh = (const Elf32_Ehdr *)file;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) ||
        eh->e_ident[EI_CLASS] != ELFCLASS32 ||
        eh->e_ident[EI_DATA] != ELFDATA2LSB ||
        eh->e_machine != EM_386 || eh->e_type != ET_EXEC ||
        eh->e_phoff == 0 || eh->e_phnum == 0 ||
        eh->e_phentsize < sizeof(Elf32_Phdr))
        die("%s is not a 32-bit x86 Multiboot ELF", path);

    for (unsigned i = 0; i < eh->e_phnum; i++) {
        const uint8_t *ph0 = file + eh->e_phoff + (uint64_t)i * eh->e_phentsize;
        if (ph0 + sizeof(Elf32_Phdr) > file + st.st_size) break;
        Elf32_Phdr ph;
        memcpy(&ph, ph0, sizeof ph);
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) continue;
        if ((uint64_t)ph.p_offset + ph.p_filesz > (uint64_t)st.st_size)
            die("%s has a segment past the end of the file", path);
        if ((uint64_t)ph.p_paddr + ph.p_memsz > ram_size ||
            ph.p_paddr + ph.p_memsz < ph.p_paddr)
            die("%s needs memory past the %lu MiB RAM limit", path,
                (unsigned long)ram_mib);
        if (ph.p_filesz)
            memcpy(ram + ph.p_paddr, file + ph.p_offset, ph.p_filesz);
        if (ph.p_memsz > ph.p_filesz)
            memset(ram + ph.p_paddr + ph.p_filesz, 0,
                   ph.p_memsz - ph.p_filesz);
    }

    *entry = eh->e_entry;
    munmap(file, (size_t)st.st_size);
    close(fd);
}

/* --------------------------------------------------------- Multiboot 2 tags */

static void mb2_tag(uint8_t **at, uint32_t type, const void *payload,
                    uint32_t len) {
    uint8_t *p = *at;
    wr32(p, type);
    wr32(p + 4, 8 + len);
    if (len) memcpy(p + 8, payload, len);
    uint32_t size = 8 + len;
    *at += (size + 7) & ~7u;
}

static void acpi_header(uint8_t *t, const char *sig, uint32_t len,
                        uint8_t revision, const char *table_id) {
    memset(t, 0, len);
    memcpy(t, sig, 4);
    wr32(t + 4, len);
    t[8] = revision;
    memcpy(t + 10, "SPIRAL", 6);
    if (table_id) memcpy(t + 16, table_id, strlen(table_id) > 8 ? 8 : strlen(table_id));
    wr32(t + 24, 1);
    memcpy(t + 28, "SPIR", 4);
    wr32(t + 32, 1);
}

static void acpi_checksum(uint8_t *t, uint32_t len) {
    t[9] = 0;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++) sum = (uint8_t)(sum + t[i]);
    t[9] = (uint8_t)(0x100 - sum);
}

static void build_acpi(void) {
    /* RSDP 2.0: a 20-byte legacy checksum and the 36-byte extended one. */
    uint8_t *p = ram + RSDP_ADDR;
    memset(p, 0, 36);
    memcpy(p, "RSD PTR ", 8);
    memcpy(p + 9, "SPIRAL", 6);
    p[15] = 2;
    wr32(p + 16, RSDT_ADDR);
    wr32(p + 20, 36);
    wr64(p + 24, XSDT_ADDR);
    p[8] = 0;
    uint8_t sum = 0;
    for (int i = 0; i < 20; i++) sum = (uint8_t)(sum + p[i]);
    p[8] = (uint8_t)(0x100 - sum);
    p[32] = 0;
    sum = 0;
    for (int i = 0; i < 36; i++) sum = (uint8_t)(sum + p[i]);
    p[32] = (uint8_t)(0x100 - sum);

    /* RSDT: FADT + MADT + MCFG, 32-bit physical addresses. */
    uint8_t *rsdt = ram + RSDT_ADDR;
    acpi_header(rsdt, "RSDT", 48, 1, "SPIRALRSDT");
    wr32(rsdt + 36, FADT_ADDR);
    wr32(rsdt + 40, MADT_ADDR);
    wr32(rsdt + 44, MCFG_ADDR);
    acpi_checksum(rsdt, 48);

    /* XSDT: the same tables as 64-bit addresses. */
    uint8_t *xsdt = ram + XSDT_ADDR;
    acpi_header(xsdt, "XSDT", 60, 1, "SPIRALXSDT");
    wr64(xsdt + 36, FADT_ADDR);
    wr64(xsdt + 44, MADT_ADDR);
    wr64(xsdt + 52, MCFG_ADDR);
    acpi_checksum(xsdt, 60);

    /*
     * FADT.  The standard PM1a control block is at 0x34 and the OS carries
     * the same port at 0x40 for the kernel's parser; PM1_CNT_LEN is also
     * duplicated at 0x4D and 0x59.  The reset register points at the
     * chipset reset port, and the DSDT supplies _S5_ = {5, 0}.
     */
    uint8_t *fadt = ram + FADT_ADDR;
    acpi_header(fadt, "FACP", 0x90, 2, "SPIRALFADT");
    wr32(fadt + 0x28, DSDT_ADDR);        /* DSDT */
    wr32(fadt + 0x30, 0x600);            /* PM1a_EVT_BLK */
    wr32(fadt + 0x34, PM1A_CNT_PORT);    /* PM1a_CNT_BLK */
    wr32(fadt + 0x40, PM1A_CNT_PORT);    /* kernel's PM1a_CNT read */
    fadt[0x4C] = 4;                      /* PM1_EVT_LEN */
    fadt[0x4D] = 2;                      /* PM1_CNT_LEN */
    fadt[0x4E] = 4;                      /* PM_TMR_LEN */
    fadt[0x59] = 2;                      /* kernel's PM1_CNT_LEN read */
    fadt[0x74] = 1;                      /* reset: I/O space */
    fadt[0x75] = 8;                      /* 8-bit register */
    fadt[0x76] = 0;
    fadt[0x77] = 1;                      /* byte access */
    wr64(fadt + 0x78, 0xCF9);            /* reset port */
    fadt[0x80] = 0x06;                   /* reset value */
    acpi_checksum(fadt, 0x90);

    /*
     * A minimal DSDT with `Name(_S5_, Package(){5, 0})`.  The kernel scans
     * the AML for the package constants; nothing is executed.
     */
    uint8_t *dsdt = ram + DSDT_ADDR;
    acpi_header(dsdt, "DSDT", 48, 2, "SPIRALDSDT");
    static const uint8_t aml[] = {
        0x08, 0x5F, 0x53, 0x35, 0x5F,      /* Name(_S5_) */
        0x12, 0x06, 0x02,                    /* Package(2) */
        0x0A, 0x05, 0x0A, 0x00,              /* 5, 0 */
    };
    memcpy(dsdt + 36, aml, sizeof aml);
    acpi_checksum(dsdt, 48);

    /* MADT: one enabled processor per vCPU, plus the IOAPIC.  The kernel
     * starts an AP only when this list has more than one entry, so the table
     * and -smp must agree. */
    uint8_t *madt = ram + MADT_ADDR;
    uint32_t madt_len = 44 + (uint32_t)ncpu * 8 + 12;
    acpi_header(madt, "APIC", madt_len, 4, "SPIRALMADT");
    wr32(madt + 36, 0xFEE00000);          /* local APIC */
    wr32(madt + 40, 1);                   /* PC-AT compatible */
    for (int i = 0; i < ncpu; i++) {
        uint8_t *e = madt + 44 + i * 8;
        e[0] = 0;                         /* processor local APIC */
        e[1] = 8;
        e[2] = (uint8_t)i;                /* ACPI processor id */
        e[3] = (uint8_t)i;                /* local APIC id */
        wr32(e + 4, 1);                   /* enabled */
    }
    uint8_t *ioapic = madt + 44 + ncpu * 8;
    ioapic[0] = 1;
    ioapic[1] = 12;
    ioapic[2] = 0;
    wr32(ioapic + 4, 0xFEC00000);
    wr32(ioapic + 8, 0);
    acpi_checksum(madt, madt_len);

    /* MCFG: configuration space is one ECAM window for bus 0.  The kernel
     * uses it for enumeration, so a scan is memory reads, not 16 Ki port
     * exits.  The window is not RAM: it is emulated below. */
    uint8_t *mcfg = ram + MCFG_ADDR;
    acpi_header(mcfg, "MCFG", 60, 1, "SPIRALMCFG");
    wr64(mcfg + 44, ECAM_BASE);           /* base address */
    wr16(mcfg + 52, 0);                   /* PCI segment 0 */
    mcfg[54] = 0;                         /* first bus */
    mcfg[55] = 0;                         /* last bus */
    acpi_checksum(mcfg, 60);
}

static void build_mb2(uint32_t *total_out) {
    uint8_t *base = ram + MB2_ADDR;
    uint8_t *p = base + 8;

    /* command line and loader name */
    mb2_tag(&p, 1, "spiral-vm", 10);
    mb2_tag(&p, 2, "spiral-vm", 10);

    /* memory map: low 1 MiB reserved, the rest usable */
    struct {
        uint64_t base, length;
        uint32_t type, reserved;
    } __attribute__((packed)) map[1] = {
        { 0x100000ULL, ram_size - 0x100000ULL, 1, 0 },
    };
    uint8_t mm[8 + sizeof map];
    wr32(mm, sizeof map[0]);
    wr32(mm + 4, 0);
    memcpy(mm + 8, map, sizeof map);
    mb2_tag(&p, 6, mm, sizeof mm);

    /* ACPI old (20 bytes) and new (36 bytes) RSDP copies */
    mb2_tag(&p, 14, ram + RSDP_ADDR, 20);
    mb2_tag(&p, 15, ram + RSDP_ADDR, 36);

    /* end tag */
    mb2_tag(&p, 0, NULL, 0);

    uint32_t total = (uint32_t)(p - base);
    if (total > MB2_MAX) die("Multiboot 2 tag tree is too large");
    wr32(base, total);
    wr32(base + 4, 0);
    *total_out = total;
}

/* ----------------------------------------------------------------- PCI model */

#define PCI_DEVS 8

typedef struct {
    bool present;
    uint8_t bus, dev, fn;
    uint16_t vendor, device;
    uint8_t revision, cls, sub, prog, hdr, irq;
    uint32_t bar[6];
    uint64_t bar_size[6];
    bool bar_io[6];
    bool sizing[6];
    uint16_t command;
} pci_fn_t;

static pci_fn_t pci_devs[PCI_DEVS];
static uint32_t pci_cfg_address;

static void pci_add(uint8_t dev, uint8_t fn, uint16_t vendor, uint16_t device,
                    uint8_t cls, uint8_t sub, uint8_t prog, uint8_t hdr) {
    for (int i = 0; i < PCI_DEVS; i++) {
        if (pci_devs[i].present) continue;
        pci_devs[i].present = true;
        pci_devs[i].bus = 0;
        pci_devs[i].dev = dev;
        pci_devs[i].fn = fn;
        pci_devs[i].vendor = vendor;
        pci_devs[i].device = device;
        pci_devs[i].cls = cls;
        pci_devs[i].sub = sub;
        pci_devs[i].prog = prog;
        pci_devs[i].hdr = hdr;
        pci_devs[i].revision = 1;
        pci_devs[i].irq = 0;
        return;
    }
    die("too many PCI devices in the model");
}

static pci_fn_t *pci_find(uint8_t bus, uint8_t dev, uint8_t fn) {
    for (int i = 0; i < PCI_DEVS; i++) {
        pci_fn_t *d = &pci_devs[i];
        if (!d->present) continue;
        if (d->bus == bus && d->dev == dev && d->fn == fn) return d;
    }
    return NULL;
}

static void xhci_pci_add(void);

static void pci_build(void) {
    memset(pci_devs, 0, sizeof pci_devs);
    /* Intel 440FX host bridge and PIIX3 ISA bridge: the classic x86 layout. */
    pci_add(0, 0, 0x8086, 0x1237, 0x06, 0x00, 0x00, 0x00);
    pci_add(1, 0, 0x8086, 0x7000, 0x06, 0x01, 0x00, 0x80);

    /* Bochs VBE display, so the graphics section has a linear framebuffer. */
    {
        pci_fn_t *d;
        pci_add(2, 0, 0x1234, 0x1111, 0x03, 0x00, 0x00, 0x00);
        d = pci_find(0, 2, 0);
        d->bar[0] = (uint32_t)BOCHS_LFB_PHYS;
        d->bar_size[0] = BOCHS_LFB_SIZE;
        d->bar_io[0] = false;
        d->bar[2] = 0xC001u;
        d->bar_size[2] = 0x20;
        d->bar_io[2] = true;
    }

    if (ivshmem_on) {
        pci_fn_t *d;
        pci_add(3, 0, 0x1AF4, 0x1110, 0xFF, 0x00, 0x00, 0x00);
        d = pci_find(0, 3, 0);
        d->bar[2] = IVSHMEM_PHYS;
        d->bar_size[2] = IVSHMEM_SIZE;
        d->bar_io[2] = false;
    }

    /* The xHCI controller every modern machine has.  It is always present,
     * so the kernel's USB path is exercised by the same image that boots on
     * hardware; --usb-keys scripts HID reports for the self-test. */
    xhci_pci_add();
}

static uint32_t pci_cfg_read(uint32_t address) {
    if (!(address & 0x80000000u)) return 0xFFFFFFFFu;
    uint8_t bus = (uint8_t)(address >> 16);
    uint8_t dev = (uint8_t)((address >> 11) & 0x1F);
    uint8_t fn = (uint8_t)((address >> 8) & 0x07);
    uint16_t off = (uint16_t)(address & 0xFC);
    pci_fn_t *d = pci_find(bus, dev, fn);
    if (!d) return 0xFFFFFFFFu;

    uint32_t v = 0;
    switch (off) {
    case 0x00:
        v = (uint32_t)d->vendor | ((uint32_t)d->device << 16);
        break;
    case 0x04:
        v = d->command;
        break;
    case 0x08:
        v = (uint32_t)d->revision | ((uint32_t)d->prog << 8) |
            ((uint32_t)d->sub << 16) | ((uint32_t)d->cls << 24);
        break;
    case 0x0C:
        v = (uint32_t)d->hdr << 16;
        break;
    case 0x3C:
        v = (uint32_t)d->irq | (1u << 8);
        break;
    default:
        if (off >= 0x10 && off < 0x28) {
            int i = (off - 0x10) / 4;
            if (d->sizing[i])
                v = (uint32_t)(~(d->bar_size[i] - 1) & 0xFFFFFFF0u);
            else
                v = d->bar[i];
        }
        break;
    }
    return v;
}

static void pci_cfg_write(uint32_t address, uint32_t value) {
    if (!(address & 0x80000000u)) return;
    uint8_t bus = (uint8_t)(address >> 16);
    uint8_t dev = (uint8_t)((address >> 11) & 0x1F);
    uint8_t fn = (uint8_t)((address >> 8) & 0x07);
    uint16_t off = (uint16_t)(address & 0xFC);
    pci_fn_t *d = pci_find(bus, dev, fn);
    if (!d) return;

    if (off == 0x04) {
        d->command = (uint16_t)value;
        return;
    }
    if (off >= 0x10 && off < 0x28) {
        int i = (off - 0x10) / 4;
        if (!d->bar_size[i]) return;
        if (value == 0xFFFFFFFFu) {
            d->sizing[i] = true;
        } else {
            d->sizing[i] = false;
            d->bar[i] = value & 0xFFFFFFF0u;
        }
    }
}

/* --------------------------------------------------------------- xHCI model */

#define XHCI_PHYS  0xFEB00000u
#define XHCI_SIZE  0x10000u
#define XHCI_PORTS 2
#define XHCI_SLOTS 16
#define XHCI_EPS   31
#define XHCI_SCRATCHPADS 2

/* One report per transfer: a boot keyboard sends 8 bytes, a boot mouse 3. */
static bool usb_keys;
static bool kbd_scripted, mouse_scripted;

typedef struct {
    bool     used, addressed, configured;
    uint32_t port;
    uint64_t dctx;
    bool     ep_on[XHCI_EPS + 1];
    uint32_t ep_type[XHCI_EPS + 1];
    uint32_t ep_mps[XHCI_EPS + 1];
    uint64_t ep_ring[XHCI_EPS + 1];
    bool     ep_ccs[XHCI_EPS + 1];
} xhci_slot_t;

typedef struct {
    uint32_t usbcmd, usbsts;
    uint32_t crcr_lo, crcr_hi, dcbaap_lo, dcbaap_hi, config;
    uint32_t erstsz, erstba_lo, erstba_hi, erdp_lo, erdp_hi;
    bool     running;
    uint64_t cmd_addr;
    bool     cmd_ccs;
    uint64_t er_start;
    uint32_t er_size, er_idx;
    bool     er_pcs;
    uint32_t portsc[XHCI_PORTS];
    xhci_slot_t slot[XHCI_SLOTS];
    uint8_t  kbd[8][8];
    int      kbd_count, kbd_next;
    uint8_t  mouse[4][3];
    int      mouse_count, mouse_next;
} xhci_state_t;

static xhci_state_t xhci;

/* Extended capability 0x20: USB Legacy Support, BIOS owns the ports and
 * SMIs are enabled until the guest takes over. */
static uint32_t xhci_legsup = 1u << 16;
static uint32_t xhci_legctl = 1;

typedef struct {
    uint64_t param, addr;
    uint32_t status, control;
} xhci_trb_t;

static void xhci_ports_init(void);

static bool xhci_gpa(uint64_t a, unsigned n) {
    return a <= ram_size && (uint64_t)n <= ram_size - a;
}

static uint32_t xhci_rd32(uint64_t a) {
    uint32_t v = 0xFFFFFFFFu;
    if (xhci_gpa(a, 4)) memcpy(&v, ram + a, 4);
    return v;
}

static void xhci_wr32(uint64_t a, uint32_t v) {
    if (xhci_gpa(a, 4)) memcpy(ram + a, &v, 4);
}

static void xhci_wr8(uint64_t a, uint8_t v) {
    if (xhci_gpa(a, 1)) ram[a] = v;
}

static bool xhci_trb(uint64_t addr, xhci_trb_t *t) {
    if (!xhci_gpa(addr, 16)) return false;
    t->addr = addr;
    t->param = (uint64_t)xhci_rd32(addr) |
               ((uint64_t)xhci_rd32(addr + 4) << 32);
    t->status = xhci_rd32(addr + 8);
    t->control = xhci_rd32(addr + 12);
    return true;
}

static void xhci_event(uint32_t type, uint32_t slot, uint32_t ep,
                        uint32_t cc, uint64_t ptr, uint32_t length) {
    if (!xhci.er_start || !xhci.er_size) return;
    uint64_t a = xhci.er_start + (uint64_t)xhci.er_idx * 16;
    uint32_t control = (slot << 24) | (ep << 16) | (type << 10) |
                       (xhci.er_pcs ? 1u : 0u);
    xhci_wr32(a + 0, (uint32_t)ptr);
    xhci_wr32(a + 4, (uint32_t)(ptr >> 32));
    xhci_wr32(a + 8, (length & 0xFFFFFFu) | (cc << 24));
    xhci_wr32(a + 12, control);
    xhci.er_idx++;
    if (xhci.er_idx >= xhci.er_size) {
        xhci.er_idx = 0;
        xhci.er_pcs = !xhci.er_pcs;
    }
}

static void xhci_complete(uint32_t slot, uint32_t cc, uint64_t cmd) {
    xhci_event(33, slot, 0, cc, cmd, 0);
}

static void xhci_pci_add(void) {
    pci_fn_t *d;
    pci_add(4, 0, 0x1B36, 0x0004, 0x0C, 0x03, 0x30, 0x00);
    d = pci_find(0, 4, 0);
    if (!d) return;
    d->bar[0] = XHCI_PHYS;
    d->bar_size[0] = XHCI_SIZE;
    d->bar_io[0] = false;
}

static void xhci_ports_init(void) {
    for (int i = 0; i < XHCI_PORTS; i++) {
        /* Port 1 is a full-speed keyboard, port 2 a SuperSpeed mouse. */
        uint32_t speed = i == 0 ? 1u : 4u;
        xhci.portsc[i] = (1u << 9) | (1u << 0) | (1u << 17) |
                         (speed << 10);
        if (i == 1) xhci.portsc[i] |= 5u << 5;   /* RxDetect: exercises LWS */
    }
    xhci.usbsts = 1;              /* halted until the guest starts it */
}

static void xhci_port_write(uint32_t port, uint32_t val) {
    uint32_t sc = xhci.portsc[port - 1];
    if (val & (1u << 4)) {        /* port reset */
        /* A USB3 port may only be reset from U0; require the LWS write first. */
        if (((sc >> 5) & 0xFu) != 0) {
            xhci.portsc[port - 1] = sc;
            return;
        }
        sc &= ~(1u << 4);
        sc |= (1u << 1) | (1u << 21);   /* enabled, reset complete */
        sc = (sc & ~(0xFu << 5));        /* link state U0 */
        xhci.portsc[port - 1] = sc;
        return;
    }
    sc &= ~(val & ((1u << 17) | (1u << 18) | (1u << 19) |
                   (1u << 20) | (1u << 21) | (1u << 22) | (1u << 23)));
    if (val & (1u << 16))              /* link state write strobe */
        sc = (sc & ~(0xFu << 5)) | ((val & 0x1E0u));
    xhci.portsc[port - 1] = sc;
}

static uint64_t xhci_dcbaa(uint32_t slot) {
    uint64_t base = (uint64_t)xhci.dcbaap_lo |
                    ((uint64_t)xhci.dcbaap_hi << 32);
    if (!base || slot < 1 || slot > XHCI_SLOTS) return 0;
    return (uint64_t)xhci_rd32(base + 8 * (slot - 1)) |
           ((uint64_t)xhci_rd32(base + 8 * (slot - 1) + 4) << 32);
}

/* Walk one ring segment, following Link TRBs.  On return *addr points at
 * the next TRB and *ccs is the cycle state the controller expects. */
static bool xhci_ring_next(uint64_t *addr, bool *ccs, xhci_trb_t *t) {
    for (int n = 0; n < 64; n++) {
        if (!xhci_trb(*addr, t)) return false;
        if ((t->control & 1) != (*ccs ? 1u : 0u)) return false;
        uint32_t type = (t->control >> 10) & 0x3F;
        if (type == 6) {                 /* Link TRB */
            *addr = t->param;
            if (t->control & 2) *ccs = !*ccs;
            continue;
        }
        *addr += 16;
        return true;
    }
    return false;
}

static void xhci_script_keys(void) {
    /* Reports are scripted once: a restart of the input section must not
     * type synthetic keystrokes into the shell that is already running. */
    if (!usb_keys || kbd_scripted) return;
    kbd_scripted = true;
    static const uint8_t keys[3] = { 0x18, 0x16, 0x05 };   /* u, s, b */
    xhci.kbd_count = 0;
    for (int i = 0; i < 3; i++) {
        memset(xhci.kbd[xhci.kbd_count], 0, 8);
        xhci.kbd[xhci.kbd_count][2] = keys[i];
        xhci.kbd_count++;
        memset(xhci.kbd[xhci.kbd_count], 0, 8);
        xhci.kbd_count++;
    }
    xhci.kbd_next = 0;
}

static void xhci_script_mouse(void) {
    if (!usb_keys || mouse_scripted) return;
    mouse_scripted = true;
    xhci.mouse[0][0] = 0; xhci.mouse[0][1] = 6; xhci.mouse[0][2] = 6;
    xhci.mouse[1][0] = 1; xhci.mouse[1][1] = 0; xhci.mouse[1][2] = 0;
    xhci.mouse[2][0] = 0; xhci.mouse[2][1] = 0; xhci.mouse[2][2] = 0;
    xhci.mouse_count = 3;
    xhci.mouse_next = 0;
}

static void xhci_address(uint32_t slotid, uint64_t ictx, uint64_t cmd) {
    if (slotid < 1 || slotid > XHCI_SLOTS || !ictx ||
        !xhci_gpa(ictx, 128)) {
        xhci_complete(slotid, 5, cmd);
        return;
    }
    xhci_slot_t *s = &xhci.slot[slotid - 1];
    uint64_t dctx = xhci_dcbaa(slotid);
    if (!dctx || !xhci_gpa(dctx, 64)) {
        xhci_complete(slotid, 5, cmd);
        return;
    }
    uint32_t drop = xhci_rd32(ictx);
    uint32_t add = xhci_rd32(ictx + 4);
    if ((drop & 3) != 0 || (add & 3) != 3) {
        xhci_complete(slotid, 5, cmd);
        return;
    }
    uint64_t sc = ictx + 32, ec = ictx + 64;
    uint32_t dinfo = xhci_rd32(sc), dinfo2 = xhci_rd32(sc + 4);
    uint32_t info2 = xhci_rd32(ec + 4);
    uint32_t mps = (info2 >> 16) & 0xFFFF;
    if (mps != 8 && mps != 16 && mps != 32 && mps != 64 &&
        mps != 128 && mps != 256 && mps != 512) {
        xhci_complete(slotid, 5, cmd);
        return;
    }
    uint64_t deq = (uint64_t)xhci_rd32(ec + 8) |
                   ((uint64_t)xhci_rd32(ec + 12) << 32);

    s->used = true;
    s->addressed = true;
    s->port = (dinfo2 >> 16) & 0xFF;
    s->dctx = dctx;
    s->ep_on[1] = true;
    s->ep_type[1] = 4;
    s->ep_mps[1] = (info2 >> 16) & 0xFFFF;
    s->ep_ring[1] = deq & ~0xFULL;
    s->ep_ccs[1] = (deq & 1) != 0;

    xhci_wr32(dctx + 0, dinfo);
    xhci_wr32(dctx + 4, dinfo2);
    xhci_wr32(dctx + 8, xhci_rd32(sc + 8));
    xhci_wr32(dctx + 12, (2u << 27) | slotid);
    xhci_wr32(dctx + 32 + 0, 1);           /* EP0 running */
    xhci_wr32(dctx + 32 + 4, xhci_rd32(ec + 4));
    xhci_wr32(dctx + 32 + 8, xhci_rd32(ec + 8));
    xhci_wr32(dctx + 32 + 12, xhci_rd32(ec + 12));
    xhci_wr32(dctx + 32 + 16, xhci_rd32(ec + 16));
    xhci_complete(slotid, 1, cmd);
}

static void xhci_configure(uint32_t slotid, uint64_t ictx, uint64_t cmd) {
    if (slotid < 1 || slotid > XHCI_SLOTS || !ictx ||
        !xhci_gpa(ictx, 32 * 33)) {
        xhci_complete(slotid, 5, cmd);
        return;
    }
    xhci_slot_t *s = &xhci.slot[slotid - 1];
    if (!s->used || !s->dctx) {
        xhci_complete(slotid, 5, cmd);
        return;
    }
    uint32_t drop = xhci_rd32(ictx);
    uint32_t add = xhci_rd32(ictx + 4);
    if ((drop & 3) != 0 || (add & 1) == 0) {
        xhci_complete(slotid, 5, cmd);
        return;
    }
    uint64_t sc = ictx + 32;
    uint32_t dinfo = xhci_rd32(sc), dinfo2 = xhci_rd32(sc + 4);
    uint64_t dctx = s->dctx;

    for (uint32_t dci = 2; dci <= XHCI_EPS; dci++) {
        if (drop & (1u << dci)) {
            s->ep_on[dci] = false;
            xhci_wr32(dctx + 32 * dci, 0);
        }
        if (!(add & (1u << dci))) continue;
        uint64_t ec = ictx + (uint64_t)(dci + 1) * 32;
        uint32_t info2 = xhci_rd32(ec + 4);
        uint32_t interval = (xhci_rd32(ec) >> 16) & 0xFF;
        uint32_t tx = xhci_rd32(ec + 16);
        uint64_t deq = (uint64_t)xhci_rd32(ec + 8) |
                       ((uint64_t)xhci_rd32(ec + 12) << 32);
        s->ep_on[dci] = true;
        s->ep_type[dci] = (info2 >> 3) & 7;
        /* A periodic endpoint with no interval or no TX info would be
         * scheduled at 0 bytes/interval on a real controller. */
        if (s->ep_type[dci] == 7) {
            /* Table 6-12: FS/LS interrupt intervals are 3..10, HS/SS 0..15.
             * Port 1 is the full-speed keyboard, port 2 the SuperSpeed mouse. */
            bool fs = s->port == 1;
            if (!(tx & 0xFFFF) || !(tx >> 16) ||
                (fs ? (interval < 3 || interval > 10) : interval > 15)) {
                xhci_complete(slotid, 5, cmd);
                return;
            }
        }
        s->ep_mps[dci] = (info2 >> 16) & 0xFFFF;
        s->ep_ring[dci] = deq & ~0xFULL;
        s->ep_ccs[dci] = (deq & 1) != 0;
        xhci_wr32(dctx + 32 * dci + 0, 1);  /* endpoint running */
        xhci_wr32(dctx + 32 * dci + 4, info2);
        xhci_wr32(dctx + 32 * dci + 8, xhci_rd32(ec + 8));
        xhci_wr32(dctx + 32 * dci + 12, xhci_rd32(ec + 12));
        xhci_wr32(dctx + 32 * dci + 16, tx);
        if (s->ep_type[dci] == 7) {          /* interrupt IN */
            if (s->port == 1) xhci_script_keys();
            else if (s->port == 2) xhci_script_mouse();
        }
    }
    xhci_wr32(dctx + 0, dinfo);
    xhci_wr32(dctx + 4, dinfo2);
    xhci_wr32(dctx + 12, (3u << 27) | slotid);
    s->configured = true;
    xhci_complete(slotid, 1, cmd);
}

static void xhci_commands(void) {
    if (!xhci.running || !xhci.cmd_addr) return;
    for (int n = 0; n < 256; n++) {
        uint64_t addr = xhci.cmd_addr;
        bool ccs = xhci.cmd_ccs;
        xhci_trb_t t;
        if (!xhci_ring_next(&addr, &ccs, &t)) break;
        xhci.cmd_addr = addr;
        xhci.cmd_ccs = ccs;
        uint32_t type = (t.control >> 10) & 0x3F;
        uint32_t slot = (t.control >> 24) & 0xFF;
        if (type == 9) {                       /* Enable Slot */
            int i;
            for (i = 0; i < XHCI_SLOTS; i++)
                if (!xhci.slot[i].used) break;
            if (i == XHCI_SLOTS) {
                xhci_complete(0, 9, t.addr);
                continue;
            }
            memset(&xhci.slot[i], 0, sizeof xhci.slot[i]);
            xhci.slot[i].used = true;
            xhci_complete((uint32_t)(i + 1), 1, t.addr);
        } else if (type == 10) {                /* Disable Slot */
            if (slot >= 1 && slot <= XHCI_SLOTS)
                memset(&xhci.slot[slot - 1], 0, sizeof xhci.slot[0]);
            xhci_complete(slot, 1, t.addr);
        } else if (type == 11) {                /* Address Device */
            xhci_address(slot, t.param, t.addr);
        } else if (type == 12) {                /* Configure Endpoint */
            xhci_configure(slot, t.param, t.addr);
        } else {
            xhci_complete(slot, 1, t.addr);
        }
    }
}

static uint32_t xhci_desc_len(uint32_t port, uint32_t dtype) {
    (void)port;
    if (dtype == 1) return 18;                 /* device */
    if (dtype == 2) return 25;                 /* configuration */
    if (dtype == 3) return 4;                  /* string (lang id) */
    return 0;
}

static void xhci_build_desc(uint32_t port, uint32_t dtype, uint8_t *b) {
    memset(b, 0, 64);
    if (dtype == 1) {
        b[0] = 18; b[1] = 1;
        b[2] = 0x00; b[3] = port == 2 ? 0x03 : 0x02;
        b[7] = port == 2 ? 9 : 6;                /* SS 512, FS 64 */
        b[8] = 0x6B; b[9] = 0x1D;               /* vendor */
        b[10] = port == 2 ? 0x02 : 0x01; b[11] = 0x01;
        b[12] = 0x00; b[13] = 0x01;
        b[17] = 1;
    } else if (dtype == 2) {
        b[0] = 9; b[1] = 2; b[2] = 25; b[3] = 0;
        b[4] = 1; b[5] = 1; b[6] = 0; b[7] = 0x80; b[8] = 50;
        b[9] = 9; b[10] = 4; b[11] = 0; b[12] = 0;
        b[13] = 1; b[14] = 3; b[15] = 1;
        b[16] = port == 2 ? 2 : 1; b[17] = 0;
        b[18] = 7; b[19] = 5; b[20] = 0x81; b[21] = 3;
        b[22] = port == 2 ? 4 : 8; b[23] = 0; b[24] = 8;
    } else if (dtype == 3) {
        b[0] = 4; b[1] = 3; b[2] = 0x09; b[3] = 0x04;
    }
}

static uint32_t xhci_ep0(uint32_t slotid, xhci_slot_t *s) {
    uint64_t addr = s->ep_ring[1];
    bool ccs = s->ep_ccs[1];
    xhci_trb_t setup, data, status;
    if (!xhci_ring_next(&addr, &ccs, &setup) ||
        ((setup.control >> 10) & 0x3F) != 2) {
        if (s->ep_ring[1]) xhci_event(32, slotid, 1, 5, setup.addr, 0);
        return 5;
    }
    uint8_t sp[8];
    if (setup.control & (1u << 6)) {
        for (int i = 0; i < 8; i++) sp[i] = (uint8_t)(setup.param >> (8 * i));
    } else {
        for (int i = 0; i < 8; i++)
            sp[i] = xhci_gpa(setup.param + (uint64_t)i, 1)
                        ? ram[setup.param + (uint64_t)i] : 0xFF;
    }
    uint16_t wlen = (uint16_t)(sp[6] | (sp[7] << 8));
    bool in = (sp[0] & 0x80) != 0;
    uint64_t daddr = 0;
    uint32_t dlen = 0;
    if (wlen) {
        if (!xhci_ring_next(&addr, &ccs, &data) ||
            ((data.control >> 10) & 0x3F) != 3) {
            xhci_event(32, slotid, 1, 5, setup.addr, 0);
            return 5;
        }
        daddr = data.param;
        dlen = data.status & 0x1FFFF;
        if (dlen > wlen) dlen = wlen;
    }
    if (!xhci_ring_next(&addr, &ccs, &status) ||
        ((status.control >> 10) & 0x3F) != 4) {
        xhci_event(32, slotid, 1, 5, setup.addr, 0);
        return 5;
    }

    uint32_t cc = 1;
    uint32_t actual = 0;
    uint8_t type = sp[0], req = sp[1];
    uint16_t value = (uint16_t)(sp[2] | (sp[3] << 8));

    if (in && (type & 0x60) == 0 && req == 6) {      /* GET_DESCRIPTOR */
        uint32_t dtype = value >> 8;
        uint32_t n = xhci_desc_len(s->port, dtype);
        if (!n) {
            cc = 6;                                  /* stall */
        } else {
            uint8_t desc[64];
            xhci_build_desc(s->port, dtype, desc);
            actual = dlen < n ? dlen : n;
            for (uint32_t i = 0; i < actual; i++)
                xhci_wr8(daddr + i, desc[i]);
            cc = actual < n ? 13 : 1;                /* short packet */
        }
    } else if (in) {
        cc = 6;
    } else {
        /* Only the OUT requests the driver is supposed to send are
         * accepted; an unknown class request stalls, as on hardware. */
        bool known = (req == 9 && type == 0x00) ||     /* SET_CONFIGURATION */
                     (req == 11 && type == 0x00) ||    /* SET_INTERFACE */
                     (req == 0x0B && type == 0x21) ||  /* SET_PROTOCOL */
                     (req == 0x0A && type == 0x21);    /* SET_IDLE */
        cc = known ? 1 : 6;
    }

    xhci_event(32, slotid, 1, cc, status.addr,
               wlen > actual ? wlen - actual : 0);
    s->ep_ring[1] = addr;
    s->ep_ccs[1] = ccs;
    uint64_t dq = addr | (ccs ? 1u : 0u);
    if (s->dctx) {
        xhci_wr32(s->dctx + 32 + 8, (uint32_t)dq);
        xhci_wr32(s->dctx + 32 + 12, (uint32_t)(dq >> 32));
    }
    return cc;
}

static void xhci_hid(uint32_t slotid, xhci_slot_t *s, uint32_t dci) {
    uint64_t addr = s->ep_ring[dci];
    bool ccs = s->ep_ccs[dci];
    xhci_trb_t t;
    if (!xhci_ring_next(&addr, &ccs, &t)) return;
    if (((t.control >> 10) & 0x3F) != 1) return;      /* Normal TRB */
    uint32_t len = t.status & 0x1FFFF;
    uint32_t n = 0;
    const uint8_t *r = NULL;
    if (s->port == 1 && xhci.kbd_next < xhci.kbd_count) {
        r = xhci.kbd[xhci.kbd_next++];
        n = 8;
    } else if (s->port == 2 && xhci.mouse_next < xhci.mouse_count) {
        r = xhci.mouse[xhci.mouse_next++];
        n = 3;
    } else {
        return;                                       /* no report yet */
    }
    if (n > len) n = len;
    for (uint32_t i = 0; i < n; i++) xhci_wr8(t.param + i, r[i]);
    xhci_event(32, slotid, dci, 1, t.addr, len - n);
    s->ep_ring[dci] = addr;
    s->ep_ccs[dci] = ccs;
    uint64_t dq = addr | (ccs ? 1u : 0u);
    if (s->dctx) {
        xhci_wr32(s->dctx + 32 * dci + 8, (uint32_t)dq);
        xhci_wr32(s->dctx + 32 * dci + 12, (uint32_t)(dq >> 32));
    }
}

static void xhci_kick(uint32_t slotid, uint32_t dci) {
    if (slotid < 1 || slotid > XHCI_SLOTS) return;
    xhci_slot_t *s = &xhci.slot[slotid - 1];
    if (!s->used || !s->ep_on[dci]) return;
    if (dci == 1) {
        (void)xhci_ep0(slotid, s);
    } else if (s->ep_type[dci] == 7) {
        xhci_hid(slotid, s, dci);
    }
}

static uint32_t xhci_reg_read(uint32_t reg) {
    if (reg == 0x00) return 0x40u | (0x0100u << 16);
    if (reg == 0x04) return (XHCI_PORTS << 24) | (1u << 8) | XHCI_SLOTS;
    if (reg == 0x08) return XHCI_SCRATCHPADS << 27;
    if (reg == 0x0C) return 0;
    if (reg == 0x10) return 1u | (0x20u << 16);   /* AC64, xECP 0x20 */
    if (reg == 0x80) return 1u | xhci_legsup;    /* USB Legacy Support */
    if (reg == 0x84) return xhci_legctl;          /* LEGCTLSTS */
    if (reg == 0x14) return 0x2000;               /* DBOFF */
    if (reg == 0x18) return 0x1000;               /* RTSOFF */
    if (reg == 0x40) return xhci.usbcmd;
    if (reg == 0x44) return xhci.usbsts | (xhci.running ? 0u : 1u);
    if (reg == 0x48) return 1;                    /* 4 KiB pages */
    if (reg == 0x58) return xhci.crcr_lo & ~0xEu;
    if (reg == 0x5C) return xhci.crcr_hi;
    if (reg == 0x70) return xhci.dcbaap_lo;
    if (reg == 0x74) return xhci.dcbaap_hi;
    if (reg == 0x78) return xhci.config;
    if (reg >= 0x440 && reg < 0x440 + 0x10u * XHCI_PORTS) {
        uint32_t i = (reg - 0x440) / 0x10;
        return (reg - 0x440) % 0x10 == 0 ? xhci.portsc[i] : 0;
    }
    if (reg == 0x1000) return 0;                  /* MFINDEX */
    if (reg >= 0x1020 && reg < 0x1040) {
        switch (reg - 0x1020) {
        case 0x00: return 0;
        case 0x04: return 0;
        case 0x08: return xhci.erstsz;
        case 0x10: return xhci.erstba_lo;
        case 0x14: return xhci.erstba_hi;
        case 0x18: return xhci.erdp_lo;
        case 0x1C: return xhci.erdp_hi;
        }
    }
    return 0;
}

static void xhci_reg_write(uint32_t reg, uint32_t val) {
    if (reg == 0x40) {                             /* USBCMD */
        xhci.usbcmd = val & 0xFFFFu;
        if (val & 2) {                              /* HCRST */
            uint32_t sc[XHCI_PORTS];
            memcpy(sc, xhci.portsc, sizeof sc);
            memset(&xhci, 0, sizeof xhci);
            memcpy(xhci.portsc, sc, sizeof sc);
            xhci.usbsts = 1;
            xhci.running = false;
            return;
        }
        /* RS starts the controller: the halted bit (HCH) clears, just as
         * on hardware.  Stopping sets it again. */
        if (val & 1) {                               /* RS */
            /* Scratchpads are mandatory before Run/Stop. */
            uint64_t dcbaa = (uint64_t)xhci.dcbaap_lo |
                             ((uint64_t)xhci.dcbaap_hi << 32);
            uint64_t sp = dcbaa ? ((uint64_t)xhci_rd32(dcbaa) |
                                  ((uint64_t)xhci_rd32(dcbaa + 4) << 32)) : 0;
            if (XHCI_SCRATCHPADS && !sp) {
                xhci.usbsts = 1;
                return;
            }
        }
        xhci.running = (val & 1) != 0;
        if (xhci.running)
            xhci.usbsts &= ~1u;
        else
            xhci.usbsts |= 1u;
        return;
    }
    if (reg == 0x44) {                             /* USBSTS, W1C */
        xhci.usbsts &= ~(val & ((1u << 2) | (1u << 3) | (1u << 4)));
        return;
    }
    if (reg == 0x58) { xhci.crcr_lo = val; return; }
    if (reg == 0x5C) {
        xhci.crcr_hi = val;
        uint64_t base = (uint64_t)(xhci.crcr_lo & ~0x3Fu) |
                        ((uint64_t)val << 32);
        if (base) {
            xhci.cmd_addr = base;
            xhci.cmd_ccs = true;
        }
        return;
    }
    if (reg == 0x70) { xhci.dcbaap_lo = val & ~0x3Fu; return; }
    if (reg == 0x74) { xhci.dcbaap_hi = val; return; }
    if (reg == 0x78) { xhci.config = val & 0xFFu; return; }
    if (reg == 0x80) {
        if (val & (1u << 24))                    /* OS ownership */
            xhci_legsup &= ~(0xFFu << 16);       /* BIOS releases */
        return;
    }
    if (reg == 0x84) { xhci_legctl = val; return; }
    if (reg >= 0x440 && reg < 0x440 + 0x10u * XHCI_PORTS) {
        uint32_t i = (reg - 0x440) / 0x10;
        if ((reg - 0x440) % 0x10 == 0) xhci_port_write(i + 1, val);
        return;
    }
    if (reg >= 0x1020 && reg < 0x1040) {
        switch (reg - 0x1020) {
        case 0x08: xhci.erstsz = val & 0xFFFFu; break;
        case 0x10: xhci.erstba_lo = val & ~0x3Fu; break;
        case 0x14: {
            xhci.erstba_hi = val;
            uint64_t base = (uint64_t)xhci.erstba_lo |
                            ((uint64_t)val << 32);
            if (base) {
                uint64_t seg = (uint64_t)xhci_rd32(base) |
                               ((uint64_t)xhci_rd32(base + 4) << 32);
                uint32_t size = xhci_rd32(base + 8);
                if (seg && size >= 16 && size <= 4096) {
                    xhci.er_start = seg;
                    xhci.er_size = size;
                    xhci.er_idx = 0;
                    xhci.er_pcs = true;
                }
            }
            break;
        }
        case 0x18: xhci.erdp_lo = val & ~8u; break;
        case 0x1C: xhci.erdp_hi = val; break;
        }
        return;
    }
    if (reg >= 0x2000 && reg < 0x2000 + 4u * (XHCI_SLOTS + 1)) {
        uint32_t i = (reg - 0x2000) / 4;
        if (i == 0) xhci_commands();
        else xhci_kick(i, val & 0xFFu);
        return;
    }
}

static void xhci_mmio(uint64_t addr, unsigned len, uint8_t *data, bool write) {
    uint64_t off = addr - XHCI_PHYS;
    unsigned i = 0;
    while (i < len) {
        uint32_t reg = (uint32_t)((off + i) & ~3u);
        unsigned start = (unsigned)((off + i) & 3u);
        unsigned n = 4 - start;
        if (n > len - i) n = len - i;
        uint32_t old = xhci_reg_read(reg);
        if (!write) {
            for (unsigned b = 0; b < n; b++)
                data[i + b] = (uint8_t)(old >> (8 * (start + b)));
        } else {
            uint32_t val = old;
            for (unsigned b = 0; b < n; b++)
                val = (val & ~(0xFFu << (8 * (start + b)))) |
                      ((uint32_t)data[i + b] << (8 * (start + b)));
            xhci_reg_write(reg, val);
        }
        i += n;
    }
}

/* ------------------------------------------------------------ ATA/IDE disk */

static uint8_t ata_status = 0x40;
static uint8_t ata_error, ata_count, ata_lba0, ata_lba1, ata_lba2, ata_drive;
static bool ata_slave;
static uint8_t ata_buf[ATA_BUF_BYTES];
static uint32_t ata_len, ata_pos;
static bool ata_data_expected;
static bool ata_data_write;

static void ata_reset(void) {
    ata_status = 0x40;
    ata_error = 0;
    ata_count = ata_lba0 = ata_lba1 = ata_lba2 = ata_drive = 0;
    ata_slave = false;
    ata_len = ata_pos = 0;
    ata_data_expected = false;
    ata_data_write = false;
}

static uint64_t ata_lba(void) {
    uint32_t hi = (uint32_t)(ata_drive & 0x0F);
    return ((uint64_t)hi << 24) | ((uint64_t)ata_lba2 << 16) |
           ((uint64_t)ata_lba1 << 8) | ata_lba0;
}

static uint32_t ata_count_sectors(void) {
    return ata_count ? ata_count : 256;
}

static void ata_identify(void) {
    uint16_t id[256];
    memset(id, 0, sizeof id);
    id[0] = 0x0040;
    id[1] = 0;
    id[3] = 16;
    id[4] = 0;
    id[6] = 63;
    const char *serial = "SPIRAL00000000000001";
    for (int i = 0; i < 10; i++) {
        id[10 + i] = (uint16_t)(((uint8_t)serial[i * 2] << 8) |
                                (uint8_t)serial[i * 2 + 1]);
    }
    const char firmware[] = "1.0.4";
    for (int i = 0; i < 4; i++)
        id[23 + i] = (uint16_t)(((uint8_t)firmware[i * 2] << 8) |
                                (uint8_t)firmware[i * 2 + 1]);
    char model[41];
    memset(model, ' ', 40);
    model[40] = 0;
    memcpy(model, "SPIRAL VIRTUAL DISK", 19);
    for (int i = 0; i < 20; i++)
        id[27 + i] = (uint16_t)(((uint8_t)model[i * 2] << 8) |
                                (uint8_t)model[i * 2 + 1]);
    id[49] = 1u << 9;               /* LBA28 supported */
    id[53] = 1;
    uint32_t sectors = (uint32_t)(disk_sectors > 0xFFFFFFFFULL
                                     ? 0xFFFFFFFFULL : disk_sectors);
    id[60] = (uint16_t)(sectors & 0xFFFF);
    id[61] = (uint16_t)(sectors >> 16);
    id[106] = 0;                     /* 512-byte logical sectors */
    memcpy(ata_buf, id, sizeof id);
    ata_len = sizeof id;
    ata_pos = 0;
    ata_data_expected = true;
    ata_data_write = false;
    ata_status = 0x48;               /* DRDY | DRQ */
}

static void ata_begin_read(void) {
    uint64_t lba = ata_lba();
    uint32_t count = ata_count_sectors();
    if (count > ATA_BUF_SECTORS) count = ATA_BUF_SECTORS;
    if (lba + count > disk_sectors || count == 0) {
        ata_status = 0x41;           /* DRDY | ERR */
        ata_error = 0x04;
        return;
    }
    ssize_t n = pread(disk_fd, ata_buf, (size_t)count * 512, (off_t)(lba * 512));
    if (n != (ssize_t)(count * 512)) {
        ata_status = 0x41;
        ata_error = 0x04;
        return;
    }
    ata_len = count * 512;
    ata_pos = 0;
    ata_data_expected = true;
    ata_data_write = false;
    ata_status = 0x48;
}

static void ata_begin_write(void) {
    uint64_t lba = ata_lba();
    uint32_t count = ata_count_sectors();
    if (count > ATA_BUF_SECTORS) count = ATA_BUF_SECTORS;
    if (lba + count > disk_sectors || count == 0) {
        ata_status = 0x41;
        ata_error = 0x04;
        return;
    }
    ata_len = count * 512;
    ata_pos = 0;
    ata_data_expected = true;
    ata_data_write = true;
    ata_status = 0x48;
}

static void ata_flush_buffer(void) {
    if (!ata_data_write || ata_pos != ata_len) return;
    uint64_t lba = ata_lba();
    ssize_t n = pwrite(disk_fd, ata_buf, ata_len, (off_t)(lba * 512));
    if (n != (ssize_t)ata_len) {
        ata_status = 0x41;
        ata_error = 0x04;
        return;
    }
    ata_data_expected = false;
    ata_status = 0x40;
}

static void ata_command(uint8_t cmd) {
    if (ata_slave) {
        ata_status = 0x00;
        return;
    }
    switch (cmd) {
    case 0xEC: ata_identify(); break;
    case 0x20: ata_begin_read(); break;
    case 0x30: ata_begin_write(); break;
    case 0xE7: ata_status = 0x40; break;
    case 0xEF: ata_status = 0x40; break;   /* SET FEATURES: no-op */
    default:
        ata_status = 0x41;
        ata_error = 0x04;
        break;
    }
}

static uint32_t ata_in(uint16_t port) {
    if (port == ATA_PRIMARY_CTL) return ata_status | 0x40;
    uint16_t off = (uint16_t)(port - ATA_PRIMARY);
    switch (off) {
    case 0: {                              /* data */
        uint16_t v = 0;
        if (ata_data_expected && !ata_data_write && ata_pos + 2 <= ata_len) {
            v = (uint16_t)(ata_buf[ata_pos] | ((uint16_t)ata_buf[ata_pos + 1] << 8));
            ata_pos += 2;
            if (ata_pos >= ata_len) {
                ata_data_expected = false;
                ata_status = 0x40;
            }
        }
        return v;
    }
    case 1: return ata_error;
    case 2: return ata_count;
    case 3: return ata_lba0;
    case 4: return ata_lba1;
    case 5: return ata_lba2;
    case 6: return ata_drive;
    case 7: return ata_status;
    default: return 0xFF;
    }
}

static void ata_out(uint16_t port, uint32_t value) {
    if (port == ATA_PRIMARY_CTL) {
        if (value & 0x04) ata_reset();        /* SRST */
        return;
    }
    uint16_t off = (uint16_t)(port - ATA_PRIMARY);
    switch (off) {
    case 0:                                 /* data */
        if (ata_data_expected && ata_data_write && ata_pos + 2 <= ata_len) {
            ata_buf[ata_pos] = (uint8_t)value;
            ata_buf[ata_pos + 1] = (uint8_t)(value >> 8);
            ata_pos += 2;
            if (ata_pos >= ata_len) ata_flush_buffer();
        }
        break;
    case 1: ata_error = (uint8_t)value; break;
    case 2: ata_count = (uint8_t)value; break;
    case 3: ata_lba0 = (uint8_t)value; break;
    case 4: ata_lba1 = (uint8_t)value; break;
    case 5: ata_lba2 = (uint8_t)value; break;
    case 6:
        ata_drive = (uint8_t)value;
        ata_slave = (value & 0x10) != 0;
        ata_status = ata_slave ? 0x00 : 0x40;
        break;
    case 7: ata_command((uint8_t)value); break;
    default: break;
    }
}

static void disk_open(void) {
    if (!disk_path[0]) return;
    disk_fd = open(disk_path, O_RDWR | O_CLOEXEC);
    if (disk_fd < 0) die("cannot open disk %s: %s", disk_path, strerror(errno));
    struct stat st;
    if (fstat(disk_fd, &st) < 0) die("cannot stat disk %s: %s", disk_path, strerror(errno));
    if (st.st_size < 512 || (st.st_size % 512))
        die("disk %s must be a whole number of 512-byte sectors", disk_path);
    disk_sectors = (uint64_t)st.st_size / 512;
    if (disk_sectors > 0x0FFFFFFFULL)
        die("disk %s is larger than LBA28 can address", disk_path);
    ata_reset();
}

/* ------------------------------------------------------------ serial/input */

static void serial_push(uint8_t b) {
    unsigned next = (serial_rx_head + 1) % sizeof serial_rx;
    if (next == serial_rx_tail) return;      /* queue full: drop */
    serial_rx[serial_rx_head] = b;
    serial_rx_head = next;
}

static bool serial_has_data(void) { return serial_rx_head != serial_rx_tail; }

static int serial_pop(void) {
    if (!serial_has_data()) return 0;
    int v = serial_rx[serial_rx_tail];
    serial_rx_tail = (serial_rx_tail + 1) % sizeof serial_rx;
    return v;
}

static bool esc_pending;

static void poll_stdin(void) {
    if (stdin_eof) return;
    for (int i = 0; i < 8; i++) {
        uint8_t b;
        ssize_t n = read(STDIN_FILENO, &b, 1);
        if (n == 1) {
            last_activity = now_ms();
            /* Ctrl-A X is the host quit key (QEMU's convention); every other
             * byte, including a lone Ctrl-A, goes to the guest's COM1. */
            if (esc_pending) {
                esc_pending = false;
                if (b == 'x' || b == 'X') { stop = true; return; }
                serial_push(0x01);
            } else if (b == 0x01) {
                esc_pending = true;
                continue;
            }
            serial_push(b);
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n == 0) stdin_eof = true;
        return;
    }
}

static void terminal_setup(void) {
    /* The guest may idle in hlt, so stdin must never block this process. */
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags >= 0) fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    stdin_is_tty = isatty(STDIN_FILENO);
    if (!stdin_is_tty) return;
    if (tcgetattr(STDIN_FILENO, &saved_termios) == 0) {
        struct termios t = saved_termios;
        cfmakeraw(&t);
        tcsetattr(STDIN_FILENO, TCSANOW, &t);
    }
}

static void terminal_restore(void) {
    if (stdin_is_tty) tcsetattr(STDIN_FILENO, TCSANOW, &saved_termios);
}

static uint32_t serial_in(uint16_t port) {
    switch (port & 7) {
    case 0: return (uint32_t)serial_pop();
    case 1: return 0;                        /* IER */
    case 2: return 0x01;                     /* IIR: no interrupt */
    case 3: return 0x03;                     /* LCR: 8N1 */
    case 4: return 0x03;                     /* MCR */
    case 5: return (uint32_t)(0x60 | (serial_has_data() ? 1 : 0));
    case 6: return 0;                        /* MSR */
    default: return 0;                       /* SCR */
    }
}

static void serial_out(uint16_t port, uint32_t value) {
    if ((port & 7) == 0) {
        char c = (char)value;
        fputc(c, stdout);
        fflush(stdout);
        last_activity = now_ms();
    }
}

/* ------------------------------------------------------------------- io in */

static uint32_t io_in(uint16_t port, unsigned size) {
    uint32_t mask = size >= 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1u);

    if (port >= 0x3F8 && port <= 0x3FF) return serial_in(port) & mask;
    if (port >= 0x2F8 && port <= 0x2FF) return 0xFF & mask;   /* no COM2 */

    if (port == 0xCFC) return pci_cfg_read(pci_cfg_address) & mask;
    if (port == 0xCF8) return pci_cfg_address & mask;
    if (port == VBE_INDEX_PORT) return vbe_index & mask;
    if (port == VBE_DATA_PORT) return vbe_get(vbe_index) & mask;
    if (port == 0x64) return ps2_status() & mask;
    if (port == 0x60) {
        uint8_t aux;
        int v = ps2_pop(&aux);
        return (v < 0 ? 0xFFu : (uint32_t)v) & mask;
    }
    if (port == 0x71) return 0;
    if (port == 0x61) return 0;

    if (disk_fd >= 0 &&
        ((port >= ATA_PRIMARY && port <= ATA_PRIMARY + 7) ||
         port == ATA_PRIMARY_CTL))
        return ata_in(port) & mask;

    if (port >= ATA_PRIMARY && port <= ATA_PRIMARY + 7) return 0xFF & mask;
    if (port == ATA_PRIMARY_CTL) return 0xFF & mask;
    if (port >= ATA_SECONDARY && port <= ATA_SECONDARY + 7) return 0xFF & mask;
    if (port == ATA_SECONDARY_CTL) return 0xFF & mask;

    if (port == 0x604 || port == 0x605) return 0;
    if (port == 0x608 || port == 0x609) return 0;
    return 0xFFFFFFFFu & mask;
}

/* ------------------------------------------------------------------ io out */

/* The port a real-mode BIOS stub writes its vector number to; see the BIOS
 * section below.  Declared here because io_out answers the service. */
#define BIOS_SERVICE_PORT 0x50u   /* an 8-bit port: the stub uses `out al, imm8` */
static void bios_service(unsigned intno);

static void io_out(uint16_t port, uint32_t value) {
    /* A real-mode boot sector's int n is routed to a stub that writes its
     * vector number here.  The kernel never runs in real mode, so a write to
     * this port from protected mode is ignored. */
    if (boot_from_disk && port == BIOS_SERVICE_PORT) {
        struct kvm_sregs s;
        if (ioctl(vcpu_fd, KVM_GET_SREGS, &s) == 0 && !(s.cr0 & 1))
            bios_service(value & 0xFF);
        return;
    }
    if (port >= 0x3F8 && port <= 0x3FF) {
        serial_out(port, value);
        return;
    }
    if (port == VBE_INDEX_PORT) {
        vbe_index = (uint16_t)(value & 0xFFFF);
        return;
    }
    if (port == VBE_DATA_PORT) {
        vbe_set(vbe_index, (uint16_t)(value & 0xFFFF));
        return;
    }
    if (port == 0xCF8) {
        pci_cfg_address = value;
        return;
    }
    if (port == 0xCFC) {
        pci_cfg_write(pci_cfg_address, value);
        return;
    }
    if (port == 0xE9) {                     /* debug console for bring-up */
        fputc((int)(value & 0xFF), stderr);
        fflush(stderr);
        return;
    }
    if (port == TEST_EXIT_PORT) {
        exit_code = (int)((value >> 1) & 0xFF);
        fprintf(stderr,
                "spiral-vm: guest test-exit %d after %.1f s "
                "(%lu runs, %lu io, %lu mmio, %lu hlt)\n",
                exit_code, (double)(now_ms() - vm_start_ms) / 1000.0,
                kvm_runs, io_exits, mmio_exits, hlt_exits);
        stop = true;
        return;
    }
    if (port == PM1A_CNT_PORT || port == PM1A_CNT_PORT + 1 ||
        port == PM1A_CNT_ALT || port == PM1A_CNT_ALT + 1) {
        if (value & (1u << 13)) {           /* SLP_EN */
            exit_code = 0;
            stop = true;
        }
        return;
    }
    if (port == 0xCF9) {
        if (value & 0x0E) { exit_code = 0; stop = true; }
        return;
    }
    if (port == 0x64 || port == 0x60) {
        if (port == 0x64 && value == 0xFE) { exit_code = 0; stop = true; return; }
        ps2_out(port, (uint8_t)value);
        return;
    }
    if (disk_fd >= 0 &&
        ((port >= ATA_PRIMARY && port <= ATA_PRIMARY + 7) ||
         port == ATA_PRIMARY_CTL)) {
        ata_out(port, value);
        return;
    }
    /* Unknown port writes (VBE, A20, CMOS, io_wait) are ignored: the kernel
     * reports the device as absent instead of receiving invented data. */
}

/* ------------------------------------------------------- BIOS (disk boot) */

/* A real-mode boot sector expects firmware services: int 10h for the screen,
 * int 13h for the disk, int 15h for A20 and the memory map, int 12h/16h/1Ah
 * for base memory, the keyboard and the tick counter.  Under KVM the CPU runs
 * the boot code natively; only the services need a model.  Every interrupt
 * vector points at a stub that pushes its number through a private I/O port,
 * so the instruction that needs the service is the one that exits to the host,
 * which answers it and performs the iret itself.  Typed input is taken from
 * the serial console, so a boot menu is selectable here exactly as it is on
 * hardware; with no key pending int 16h reports "no key" and a menu times
 * out. */

#define BIOS_STUB_BASE 0xF0000ull
#define BIOS_STUB_STRIDE 16u
#define BIOS_EXT_MEM_KB 639u          /* conventional memory reported to the guest */

static uint8_t *gpa_ptr(uint32_t phys, uint32_t n);
static void ata_reset(void);
static int bios_key = -1;      /* typeahead peeked by int 16h AH=01 */

static void bios_ivt_install(void) {
    uint8_t *ivt = gpa_ptr(0, 1024);
    if (!ivt) return;
    memset(ivt, 0, 1024);
    for (unsigned n = 0; n < 256; n++) {
        uint8_t *stub = gpa_ptr((uint32_t)(BIOS_STUB_BASE + n * BIOS_STUB_STRIDE),
                                BIOS_STUB_STRIDE);
        if (!stub) break;
        memset(stub, 0x90, BIOS_STUB_STRIDE);
        /* push ax; mov $n, al; out al, 0x50 - an I/O exit is delivered to
         * userspace on every host, unlike hlt, which an in-kernel irqchip may
         * absorb.  AX is pushed so the service can restore the caller's AL. */
        stub[0] = 0x50;
        stub[1] = 0xB0;
        stub[2] = (uint8_t)n;
        stub[3] = 0xE6;                       /* out al, imm8 */
        stub[4] = (uint8_t)BIOS_SERVICE_PORT;
        uint16_t off = (uint16_t)(n * BIOS_STUB_STRIDE);
        uint16_t seg = (uint16_t)(BIOS_STUB_BASE >> 4);
        ivt[n * 4 + 0] = (uint8_t)(off & 0xFF);
        ivt[n * 4 + 1] = (uint8_t)(off >> 8);
        ivt[n * 4 + 2] = (uint8_t)(seg & 0xFF);
        ivt[n * 4 + 3] = (uint8_t)(seg >> 8);
    }
}

static inline uint8_t *gpa_ptr(uint32_t phys, uint32_t n) {
    if ((uint64_t)phys + n > ram_size) return NULL;
    return ram + phys;
}

static uint16_t gm16(uint32_t a) {
    uint8_t *p = gpa_ptr(a, 2);
    return p ? (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)) : 0;
}

static uint32_t gm32(uint32_t a) {
    uint8_t *p = gpa_ptr(a, 4);
    if (!p) return 0;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* One 64 KiB bounce buffer: the DAP can name a buffer above the RAM the host
 * mapped, so the read is bounds-checked before a byte reaches the guest. */
static uint8_t bios_buf[65536];

static int bios_disk_read(uint64_t lba, uint32_t count, uint32_t dest) {
    if (disk_fd < 0 || !count) return 0x04;             /* no drive / no sectors */
    if (lba >= disk_sectors || count > disk_sectors - lba) return 0x04;
    uint64_t bytes = (uint64_t)count * 512;
    if ((uint64_t)dest + bytes > ram_size) return 0x09; /* DMA boundary */
    last_activity = now_ms();
    while (count) {
        uint32_t n = count > 128 ? 128 : count;
        ssize_t got = pread(disk_fd, bios_buf, (size_t)n * 512, (off_t)(lba * 512));
        if (got != (ssize_t)((size_t)n * 512)) return 0x04;
        memcpy(ram + dest, bios_buf, (size_t)n * 512);
        dest += n * 512;
        lba += n;
        count -= n;
    }
    return 0;
}

static int bios_serial_mirror;      /* SPIRAL_VM_BIOS_SERIAL: int 10h to COM1 */

static void bios_teletype(uint8_t c) {
    static uint8_t last;
    /* The boot code writes COM1 itself, so mirroring int 10h here would print
     * every character twice.  Only a sector that has no serial driver of its
     * own needs this, which is what the environment variable is for. */
    if (!bios_serial_mirror) return;
    switch (c) {
    case '\n':
        if (last != '\r') serial_out(0x3F8, '\r');
        serial_out(0x3F8, '\n');
        break;
    case '\r':
        serial_out(0x3F8, '\r');
        break;
    case '\b':
        serial_out(0x3F8, '\b');
        serial_out(0x3F8, ' ');
        serial_out(0x3F8, '\b');
        break;
    default:
        serial_out(0x3F8, c);
        break;
    }
    last = c;
}

/* The memory map an int 15h/0xE820 caller expects: conventional memory, the
 * VGA/BIOS hole, the rest of the guest's RAM, and the top of the 4 GiB space
 * as reserved so nothing allocates over the framebuffer BAR. */
static unsigned bios_e820_entry(unsigned index, uint64_t *base, uint64_t *len,
                                uint32_t *type) {
    uint64_t above = ram_size > 0x100000ull ? ram_size - 0x100000ull : 0;
    switch (index) {
    case 0: *base = 0; *len = 0x9FC00ull; *type = 1; return 1;
    case 1: *base = 0x9FC00ull; *len = 0x400ull; *type = 2; return 1;
    case 2:
        if (!above) return 0;
        *base = 0x100000ull; *len = above; *type = 1; return 1;
    case 3:
        if (!above) return 0;
        *base = ram_size; *len = 0x100000000ull - ram_size; *type = 2; return 1;
    default: return 0;
    }
}

/* Emulate the interrupt that stopped the vCPU, then perform the iret.  The
 * caller's frame is six bytes wide because real mode pushes 16-bit values,
 * and the stub adds a saved AX, so the frame starts eight bytes above SP. */
static void bios_service(unsigned intno) {
    struct kvm_regs regs;
    struct kvm_sregs sregs;
    if (ioctl(vcpu_fd, KVM_GET_REGS, &regs) < 0) return;
    if (ioctl(vcpu_fd, KVM_GET_SREGS, &sregs) < 0) return;

    /* The stub pushed the caller's AX before loading the vector number. */
    uint32_t ax = gm16((uint32_t)(sregs.ss.base + (regs.rsp & 0xFFFF)));
    uint32_t bx = (uint32_t)(regs.rbx & 0xFFFF);
    uint32_t cx = (uint32_t)(regs.rcx & 0xFFFF);
    uint32_t dx = (uint32_t)(regs.rdx & 0xFFFF);
    uint32_t si = (uint32_t)(regs.rsi & 0xFFFF);
    uint32_t di = (uint32_t)(regs.rdi & 0xFFFF);
    uint32_t ds = (uint32_t)sregs.ds.base;
    uint32_t es = (uint32_t)sregs.es.base;
    uint32_t ss = (uint32_t)sregs.ss.base;
    uint32_t new_cf = 0, new_zf = 0;
    uint16_t out_ax = (uint16_t)ax, out_bx = (uint16_t)bx;
    uint16_t out_cx = (uint16_t)cx, out_dx = (uint16_t)dx;
    bool iret = true;
    bool e820_ok = false;

    if (getenv("SPIRAL_VM_TRACE"))
        fprintf(stderr, "bios: int %02x ax=%04x bx=%04x cx=%04x dx=%04x "
                        "rip=%08llx cs=%04x\n",
                intno, (unsigned)ax, (unsigned)bx, (unsigned)cx, (unsigned)dx,
                (unsigned long long)regs.rip, (unsigned)sregs.cs.selector);

    switch (intno) {
    case 0x10: {                             /* video */
        uint8_t ah = (uint8_t)(ax >> 8);
        if (ah == 0x0E) {
            bios_teletype((uint8_t)ax);      /* AL = character */
            out_ax = (uint16_t)ax;
        } else if (ah == 0x00) {             /* set mode: there is no text VGA */
            out_ax = (uint16_t)ax;
        } else if (ah == 0x03) {             /* cursor position */
            out_dx = 0;
            out_cx = 0;
        } else if (ah == 0x0F) {             /* current mode */
            out_ax = (uint16_t)(0x0003 | (ax & 0x00FF));
            out_bx = (uint16_t)(80 | (25 << 8));
        }
        break;
    }
    case 0x11:                               /* video parameter table: absent */
        break;
    case 0x12:                               /* base memory, KiB */
        out_ax = BIOS_EXT_MEM_KB;
        break;
    case 0x13: {                             /* disk */
        uint8_t ah = (uint8_t)(ax >> 8);
        uint16_t status = 0;
        if (ah == 0x00) {                    /* reset */
            ata_reset();
        } else if (ah == 0x08) {             /* drive parameters */
            out_cx = 63;                     /* sectors per track, cylinder hi bits */
            out_dx = (uint16_t)(1 | (15 << 8));
        } else if (ah == 0x41) {             /* extensions present */
            out_bx = 0xAA55;
            out_ax = (uint16_t)(0x4100 | (ax & 0xFF));
        } else if (ah == 0x42) {             /* extended read, DAP at DS:SI */
            uint32_t dap = ds + si;
            uint16_t count = gm16(dap + 2);
            uint16_t off = gm16(dap + 4);
            uint16_t seg = gm16(dap + 6);
            uint32_t lba = gm32(dap + 8);
            uint32_t hi = gm32(dap + 12);
            uint64_t full = (uint64_t)lba | ((uint64_t)hi << 32);
            status = (uint16_t)bios_disk_read(full, count, ((uint32_t)seg << 4) + off);
            if (!status)
                out_ax = (uint16_t)(count > 0x7F ? 0x7F : count);   /* AL = read */
        } else if (ah == 0x02) {             /* CHS read */
            uint8_t count = (uint8_t)(ax & 0xFF);
            uint32_t cyl = (uint32_t)(((cx & 0xC0) << 2) | (cx & 0xFF));
            uint32_t head = (uint32_t)(dx >> 8);
            uint32_t sector = (uint32_t)(cx & 0x3F);
            if (!sector) status = 0x04;
            else {
                uint64_t lba = ((uint64_t)cyl * 16 + head) * 63 + (sector - 1);
                status = (uint16_t)bios_disk_read(lba, count, es + (bx & 0xFFFF));
            }
            if (!status) out_ax = (uint16_t)(count << 8);
        } else {
            status = 0x01;                   /* invalid function */
        }
        if (status) {
            out_ax = (uint16_t)((status << 8) | (ax & 0xFF));
            new_cf = 1;
        }
        break;
    }
    case 0x15: {                             /* system services */
        uint8_t ah = (uint8_t)(ax >> 8);
        uint8_t al = (uint8_t)(ax & 0xFF);
        if (ax == 0x2401) {                  /* enable A20: always on */
            out_ax = 0;
        } else if (ax == 0x2402) {           /* A20 status */
            out_ax = 0x0001;
        } else if (ax == 0x2400 || ax == 0x2403) {
            out_ax = 0;
        } else if (ax == 0xE820) {
            uint32_t index = (uint32_t)(bx & 0xFFFF);
            uint64_t base = 0, len = 0;
            uint32_t type = 0;
            if (!bios_e820_entry(index, &base, &len, &type)) {
                new_cf = 1;                  /* end of the map */
            } else {
                uint32_t dst = es + di;
                unsigned size = cx >= 24 ? 24 : 20;
                uint8_t *p = gpa_ptr(dst, size);
                if (!p) {
                    new_cf = 1;
                } else {
                    memset(p, 0, size);
                    for (unsigned b = 0; b < 8; b++) {
                        p[b] = (uint8_t)(base >> (b * 8));
                        p[8 + b] = (uint8_t)(len >> (b * 8));
                    }
                    for (unsigned b = 0; b < 4; b++)
                        p[16 + b] = (uint8_t)(type >> (b * 8));
                    out_ax = (uint16_t)((0xE820 << 8) | 0x00);
                    out_bx = (uint16_t)(index + 1);
                    out_cx = (uint16_t)size;
                    out_dx = 0x4150;
                    e820_ok = true;      /* EAX/EDX carry a 32-bit signature */
                }
            }
        } else if (ax == 0xE801) {           /* memory above 1 MiB / above 16 MiB */
            /* AX = KiB between 1 and 16 MiB, BX = 64 KiB blocks above 16 MiB,
             * CX/DX the same pair.  Reporting a constant here made a boot
             * loaders see the wrong machine size. */
            uint64_t above1 = ram_size > 0x100000ull ? ram_size - 0x100000ull : 0;
            uint64_t low_kb = above1 >> 10;
            if (low_kb > 0xF000) low_kb = 0xF000;     /* 15 MiB window */
            uint64_t high_64k = ram_size > 0x1000000ull
                                  ? (ram_size - 0x1000000ull) >> 16 : 0;
            if (high_64k > 0xFFFF) high_64k = 0xFFFF;
            out_ax = (uint16_t)low_kb;
            out_bx = (uint16_t)high_64k;
            out_cx = out_ax;
            out_dx = out_bx;
        } else if (ah == 0x88) {             /* extended memory, KiB */
            uint64_t kb = (ram_size > 0x100000ull ? ram_size - 0x100000ull : 0) >> 10;
            out_ax = (uint16_t)(kb > 0xFFFF ? 0xFFFF : kb);
        } else if (ax == 0x8600 || ax == 0x8601) {
            out_ax = 0;                      /* delay: the host clock is enough */
        } else if (ah == 0x86) {
            out_ax = 0;
        } else {
            new_cf = 1;                      /* unsupported */
            out_ax = (uint16_t)(0x8600 | al);
        }
        break;
    }
    case 0x16: {                             /* keyboard: serial input */
        uint8_t ah = (uint8_t)(ax >> 8);
        if (ah == 0x01 && bios_key < 0 && serial_has_data())
            bios_key = serial_pop() & 0xFF;
        if (ah == 0x00 && bios_key < 0 && serial_has_data())
            bios_key = serial_pop() & 0xFF;
        if (bios_key >= 0 && (ah == 0x00 || ah == 0x01)) {
            out_ax = (uint16_t)((0x00 << 8) | bios_key);   /* AH = scan code */
            new_zf = 0;
            if (ah == 0x00) bios_key = -1;    /* AH=01 peeks, AH=00 consumes */
        } else {
            out_ax = 0;
            new_zf = 1;
        }
        break;
    }
    case 0x1A: {                             /* tick counter */
        if ((uint8_t)(ax >> 8) == 0) {
            uint64_t ms = now_ms();
            uint32_t ticks = (uint32_t)(ms * 182u / 10000u);
            out_cx = (uint16_t)(ticks >> 16);
            out_dx = (uint16_t)ticks;
            out_ax = 0;
        }
        break;
    }
    case 0x00: case 0x06: case 0x0D: case 0x0E: {
        /* A real-mode fault: the boot code is broken, and re-running the
         * faulting instruction would loop forever.  Name the address. */
        static const char *const names[] = {
            "divide error", "invalid opcode", "general protection",
            "page fault",
        };
        unsigned which = intno == 0x00 ? 0 : intno == 0x06 ? 1 :
                         intno == 0x0D ? 2 : 3;
        fprintf(stderr, "spiral-vm: guest %s in the boot code at %04x:%04x, "
                        "stopping (rip=%08llx cs=%04x base=%08llx ss=%08llx "
                        "rsp=%08llx)\n", names[which],
                gm16(ss + (uint32_t)(regs.rsp & 0xFFFF) + 4),
                gm16(ss + (uint32_t)(regs.rsp & 0xFFFF) + 2),
                (unsigned long long)regs.rip, (unsigned)sregs.cs.selector,
                (unsigned long long)sregs.cs.base,
                (unsigned long long)sregs.ss.base,
                (unsigned long long)regs.rsp);
        exit_code = 1;
        stop = true;
        iret = false;
        break;
    }
    case 0x19:                               /* reboot */
        fprintf(stderr, "spiral-vm: guest requested a reboot (int 19h)\n");
        stop = true;
        iret = false;
        break;
    default:
        break;                               /* unsupported: return unchanged */
    }

    if (!iret) return;

    /* iret: pop IP, CS and FLAGS, then resume with the caller's flags plus the
     * CF/ZF the service returns. */
    uint32_t frame = ss + (uint32_t)(regs.rsp & 0xFFFF) + 2;
    uint16_t ip = gm16(frame);
    uint16_t cs = gm16(frame + 2);
    uint16_t flags = gm16(frame + 4);
    regs.rsp = (regs.rsp + 8) & 0xFFFF;
    regs.rip = ip;
    regs.rflags = (uint64_t)((flags & ~0x8D5u) | 0x2u) | new_cf | (new_zf ? 0x40u : 0);
    regs.rax = (regs.rax & 0xFFFFFFFFFFFF0000ull) | out_ax;
    regs.rbx = (regs.rbx & 0xFFFFFFFFFFFF0000ull) | out_bx;
    regs.rcx = (regs.rcx & 0xFFFFFFFFFFFF0000ull) | out_cx;
    regs.rdx = (regs.rdx & 0xFFFFFFFFFFFF0000ull) | out_dx;
    if (e820_ok) {
        regs.rax = (regs.rax & 0xFFFFFFFF00000000ull) | 0x534D4150ull;
        regs.rdx = (regs.rdx & 0xFFFFFFFF00000000ull) | 0x534D4150ull;
    }
    sregs.cs.base = (uint64_t)cs << 4;
    sregs.cs.limit = 0xFFFF;
    sregs.cs.selector = cs;
    sregs.cs.type = 11;
    sregs.cs.s = 1;
    sregs.cs.present = 1;
    sregs.cs.dpl = 0;
    sregs.cs.db = 0;
    sregs.cs.l = 0;
    sregs.cs.g = 0;
    if (ioctl(vcpu_fd, KVM_SET_SREGS, &sregs) < 0) return;
    if (ioctl(vcpu_fd, KVM_SET_REGS, &regs) < 0) return;
}

/* The page reserved with KVM_SET_TSS_ADDR; the guest's TR points into it. */
#define KVM_TSS_PAGE    0xFFFBD000UL

static void kvm_ioctl(int fd, unsigned long req, void *arg, const char *what) {
    if (ioctl(fd, req, arg) < 0)
        die("%s: %s", what, strerror(errno));
}

/* Program the state a Multiboot loader hands a kernel: 32-bit protected mode
 * with paging off, the boot magic in EAX and the information pointer in EBX.
 * --check-kvm goes through this same function, so it enters exactly the state
 * a real boot enters.  Returns -1 with errno set on failure. */
static int program_entry_state(int vcpu, uint32_t entry, uint32_t mb2_addr) {
    struct kvm_sregs sregs;
    memset(&sregs, 0, sizeof sregs);
    if (ioctl(vcpu, KVM_GET_SREGS, &sregs) < 0) return -1;

    struct kvm_segment code;
    memset(&code, 0, sizeof code);
    code.base = 0;
    code.limit = 0xFFFFFFFF;
    code.selector = 0x08;
    code.type = 11;                 /* execute/read, accessed */
    code.present = 1;
    code.dpl = 0;
    code.db = 1;
    code.s = 1;
    code.l = 0;
    code.g = 1;

    struct kvm_segment data;
    memset(&data, 0, sizeof data);
    data.base = 0;
    data.limit = 0xFFFFFFFF;
    data.selector = 0x10;
    data.type = 3;                  /* read/write, accessed */
    data.present = 1;
    data.dpl = 0;
    data.db = 1;
    data.s = 1;
    data.l = 0;
    data.g = 1;

    /* A busy 32-bit TSS, the way firmware and QEMU leave TR.  A protected-mode
     * guest with an unusable TR is rejected by Intel's VM-entry checks even
     * though AMD SVM accepts it. */
    struct kvm_segment tss;
    memset(&tss, 0, sizeof tss);
    tss.base = KVM_TSS_PAGE;
    tss.limit = 0x67;               /* 32-bit TSS, no I/O permission bitmap */
    tss.selector = 0x28;
    tss.type = 11;                  /* busy 32-bit TSS */
    tss.present = 1;
    tss.dpl = 0;
    tss.db = 0;
    tss.s = 0;
    tss.g = 0;

    sregs.cs = code;
    sregs.ss = sregs.ds = sregs.es = sregs.fs = sregs.gs = data;
    sregs.tr = tss;
    sregs.ldt.unusable = 1;
    sregs.cr0 = 0x11;                /* PE + ET: protected mode, paging off */
    sregs.cr3 = 0;
    sregs.cr4 = 0;
    sregs.efer = 0;
    if (ioctl(vcpu, KVM_SET_SREGS, &sregs) < 0) return -1;

    struct kvm_regs regs;
    memset(&regs, 0, sizeof regs);
    regs.rip = entry;
    regs.rflags = 0x02;              /* reserved bit 1, interrupts off */
    regs.rax = 0x36D76289;           /* Multiboot 2 boot magic */
    regs.rbx = mb2_addr;
    regs.rsp = 0;
    if (ioctl(vcpu, KVM_SET_REGS, &regs) < 0) return -1;
    return 0;
}

/* Real mode as firmware leaves it for a boot sector: CS:0000 -> 0000:7C00,
 * flat 64 KiB data segments, IF=0, and DL naming the boot drive.  Paging and
 * long mode are off; the boot code turns them on itself, exactly as it does
 * on a physical machine. */
static int program_real_mode_state(int vcpu) {
    struct kvm_sregs sregs;
    memset(&sregs, 0, sizeof sregs);
    if (ioctl(vcpu, KVM_GET_SREGS, &sregs) < 0) return -1;

    struct kvm_segment code;
    memset(&code, 0, sizeof code);
    /* Firmware transfers control with `ljmp 0000:7C00`, so both the base and
     * the pushed CS are 0 and every offset in the sector is a physical low
     * address.  A nonzero base would make the iret frame (which stores the
     * 16-bit offset, not the linear address) return into the IVT. */
    code.base = 0;
    code.limit = 0xFFFF;
    code.selector = 0;
    code.type = 11;                 /* execute/read, accessed */
    code.present = 1;
    code.dpl = 0;
    code.db = 0;                    /* 16-bit code */
    code.s = 1;
    code.l = 0;
    code.g = 0;

    struct kvm_segment data;
    memset(&data, 0, sizeof data);
    data.base = 0;
    data.limit = 0xFFFF;
    data.selector = 0;
    data.type = 3;                  /* read/write, accessed */
    data.present = 1;
    data.dpl = 0;
    data.db = 0;
    data.s = 1;
    data.l = 0;
    data.g = 0;

    /* A boot sector may turn on protected mode itself (a realmode-to-flat
     * trampoline), and Intel rejects a protected-mode entry with an unusable
     * TR.  Point TR at the reserved page from the start, exactly as the
     * kernel entry path does, so the guest can enable PE in either mode. */
    struct kvm_segment tss;
    memset(&tss, 0, sizeof tss);
    tss.base = KVM_TSS_PAGE;
    tss.limit = 0x67;
    tss.selector = 0x28;
    tss.type = 11;                  /* busy 32-bit TSS */
    tss.present = 1;
    tss.dpl = 0;
    tss.db = 0;
    tss.s = 0;
    tss.g = 0;

    sregs.cs = code;
    sregs.ds = sregs.es = sregs.fs = sregs.gs = data;
    sregs.ss = data;
    sregs.tr = tss;
    sregs.ldt.unusable = 1;
    sregs.cr0 = 0;                  /* real mode: PE and PG off */
    sregs.cr3 = 0;
    sregs.cr4 = 0;
    sregs.efer = 0;
    if (ioctl(vcpu, KVM_SET_SREGS, &sregs) < 0) return -1;

    struct kvm_regs regs;
    memset(&regs, 0, sizeof regs);
    regs.rip = 0x7C00;
    regs.rsp = 0x7C00;
    regs.rflags = 0x02;             /* reserved bit 1, interrupts off */
    regs.rdx = 0x80;                /* DL = first fixed disk */
    if (ioctl(vcpu, KVM_SET_REGS, &regs) < 0) return -1;
    return 0;
}

static void kvm_init(uint32_t entry, uint32_t mb2_addr) {
    kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kvm_fd < 0)
        die("no /dev/kvm: %s (enable KVM or run on hardware)", strerror(errno));
    if (ioctl(kvm_fd, KVM_GET_API_VERSION, 0) != KVM_API_VERSION)
        die("unexpected KVM API version");

    vm_fd = ioctl(kvm_fd, KVM_CREATE_VM, 0);
    if (vm_fd < 0) die("KVM_CREATE_VM: %s", strerror(errno));

    struct kvm_userspace_memory_region region;
    memset(&region, 0, sizeof region);
    region.slot = 0;
    region.guest_phys_addr = 0;
    region.memory_size = ram_size;
    region.userspace_addr = (uint64_t)(uintptr_t)ram;
    kvm_ioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &region,
              "KVM_SET_USER_MEMORY_REGION");

    lfb_mem = mmap(NULL, BOCHS_LFB_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (lfb_mem == MAP_FAILED) die("cannot map the framebuffer: %s", strerror(errno));
    memset(lfb_mem, 0, BOCHS_LFB_SIZE);
    memset(&region, 0, sizeof region);
    region.slot = 1;
    region.guest_phys_addr = BOCHS_LFB_PHYS;
    region.memory_size = BOCHS_LFB_SIZE;
    region.userspace_addr = (uint64_t)(uintptr_t)lfb_mem;
    kvm_ioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &region,
              "KVM_SET_USER_MEMORY_REGION (framebuffer)");

    kvm_ioctl(vm_fd, KVM_SET_TSS_ADDR, (void *)KVM_TSS_PAGE,
              "KVM_SET_TSS_ADDR");
    kvm_ioctl(vm_fd, KVM_CREATE_IRQCHIP, NULL, "KVM_CREATE_IRQCHIP");
#ifdef KVM_CREATE_PIT2
    {
        struct kvm_pit_config pit;
        memset(&pit, 0, sizeof pit);
        pit.flags = 0;
        if (ioctl(vm_fd, KVM_CREATE_PIT2, &pit) < 0)
            fprintf(stderr, "spiral-vm: no in-kernel PIT: %s\n", strerror(errno));
    }
#endif

    /* A vCPU without an explicit CPUID is not a full CPU: the APs came up
     * without LM in CPUID and KVM rejected their EFER write.  Program the
     * supported feature set once for the whole VM, as QEMU does. */
    static struct {
        struct kvm_cpuid2 hdr;
        struct kvm_cpuid_entry2 entries[256];
    } cpuid;
    memset(&cpuid, 0, sizeof cpuid);
    cpuid.hdr.nent = 256;
    if (ioctl(kvm_fd, KVM_GET_SUPPORTED_CPUID, &cpuid) < 0)
        die("KVM_GET_SUPPORTED_CPUID: %s", strerror(errno));

    int run_size = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (run_size < (int)sizeof(struct kvm_run)) die("KVM run size is too small");
    for (int i = 0; i < ncpu; i++) {
        struct vcpu *v = &vcpu_tab[i];
        v->id = i;
        v->fd = ioctl(vm_fd, KVM_CREATE_VCPU, i);
        if (v->fd < 0) die("KVM_CREATE_VCPU %d: %s", i, strerror(errno));
        /* CPUID is per-vCPU: without it an AP has no LM/NX feature bits and
         * KVM rejects the EFER write that enters long mode.  Leaf 1's EBX
         * carries the logical APIC id; the supported set has the host's id,
         * so patch it per vCPU or the guest's CPUID-derived id will not match
         * the MADT and IPIs go to the wrong CPU. */
        for (unsigned e = 0; e < cpuid.hdr.nent; e++) {
            if (cpuid.entries[e].function == 1)
                cpuid.entries[e].ebx = (cpuid.entries[e].ebx & 0x00FFFFFFu) |
                                       ((uint32_t)i << 24);
            else if (cpuid.entries[e].function == 0x0B ||
                     cpuid.entries[e].function == 0x1F)
                cpuid.entries[e].edx = (uint32_t)i;
        }
        if (ioctl(v->fd, KVM_SET_CPUID2, &cpuid) < 0)
            die("KVM_SET_CPUID2 vCPU %d: %s", i, strerror(errno));
        v->run = mmap(NULL, (size_t)run_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                      v->fd, 0);
        if (v->run == MAP_FAILED)
            die("cannot map the KVM run page for vCPU %d: %s", i, strerror(errno));
    }
    /* Only the boot CPU is programmed.  The APs stay in their reset state and
     * KVM's in-kernel local APIC starts them when the guest sends INIT/SIPI. */
    if (boot_from_disk) {
        if (program_real_mode_state(vcpu_tab[0].fd) < 0)
            die("cannot program the real-mode boot state: %s (%s)",
                strerror(errno), "KVM refused CS.base=0x7C00/CR0.PE=0");
    } else if (program_entry_state(vcpu_tab[0].fd, entry, mb2_addr) < 0) {
        die("cannot program the guest entry state: %s", strerror(errno));
    }
}

/* ----------------------------------------------------------------- ivshmem */

static void ivshmem_open(void) {
    if (!ivshmem_on) return;
    if (!ivshmem_path[0]) die("ivshmem is enabled without a memory file");
    int fd = open(ivshmem_path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        die("cannot open ivshmem file %s: %s (start the peer first)",
            ivshmem_path, strerror(errno));
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < IVSHMEM_SIZE)
        die("ivshmem file %s is smaller than %u bytes", ivshmem_path,
            IVSHMEM_SIZE);
    ivshmem_map = mmap(NULL, IVSHMEM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
                       fd, 0);
    if (ivshmem_map == MAP_FAILED)
        die("cannot map ivshmem file %s: %s", ivshmem_path, strerror(errno));
    close(fd);
}

/* ------------------------------------------------------------------ run loop */

static void handle_io(void) {
    unsigned count = run->io.count ? run->io.count : 1;
    unsigned size = run->io.size ? run->io.size : 1;
    uint8_t *data = (uint8_t *)run + run->io.data_offset;
    bool in = run->io.direction == KVM_EXIT_IO_IN;
    for (unsigned i = 0; i < count && !stop; i++) {
        uint32_t v = 0;
        for (unsigned b = 0; b < size && b < 4; b++)
            v |= (uint32_t)data[i * size + b] << (8 * b);
        if (in) {
            uint32_t r = io_in(run->io.port, size);
            for (unsigned b = 0; b < size && b < 4; b++)
                data[i * size + b] = (uint8_t)(r >> (8 * b));
        } else {
            io_out(run->io.port, v);
        }
    }
}

static void handle_ecam(uint64_t addr, unsigned len, uint8_t *data,
                         bool write) {
    uint64_t off = addr - ECAM_BASE;
    uint8_t dev = (uint8_t)((off >> 15) & 0x1F);
    uint8_t fn = (uint8_t)((off >> 12) & 0x07);
    uint16_t reg = (uint16_t)(off & 0xFC);
    uint32_t address = 0x80000000u | ((uint32_t)dev << 11) |
                       ((uint32_t)fn << 8) | reg;
    uint32_t old = pci_cfg_read(address);

    if (write) {
        uint32_t v = 0;
        for (unsigned b = 0; b < len && b < 4; b++)
            v |= (uint32_t)data[b] << (8 * b);
        if (len >= 4) {
            pci_cfg_write(address, v);
        } else {
            unsigned shift = (unsigned)(off & 3) * 8;
            uint32_t mask = (1u << (len * 8)) - 1u;
            pci_cfg_write(address, (old & ~(mask << shift)) | (v << shift));
        }
    } else {
        for (unsigned b = 0; b < len && b < 4; b++)
            data[b] = (uint8_t)(old >> (8 * b));
    }
}

static void handle_mmio(void) {
    uint64_t addr = run->mmio.phys_addr;
    unsigned len = run->mmio.len;
    uint8_t *data = run->mmio.data;
    bool write = run->mmio.is_write != 0;

    if (addr >= ECAM_BASE && addr + len <= ECAM_BASE + ECAM_SIZE) {
        handle_ecam(addr, len, data, write);
        return;
    }
    if (addr >= XHCI_PHYS && addr + len <= XHCI_PHYS + XHCI_SIZE) {
        xhci_mmio(addr, len, data, write);
        return;
    }
    if (ivshmem_map && addr >= IVSHMEM_PHYS &&
        addr + len <= IVSHMEM_PHYS + IVSHMEM_SIZE) {
        size_t off = (size_t)(addr - IVSHMEM_PHYS);
        if (write) memcpy(ivshmem_map + off, data, len);
        else memcpy(data, ivshmem_map + off, len);
        return;
    }
    if (!write) memset(data, 0xFF, len);
}

static uint64_t now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000 + (uint64_t)tv.tv_usec / 1000;
}

/* A capability probe, not a permission probe.  An openable /dev/kvm and a
 * successful KVM_CREATE_VM are not enough: a host without nested
 * virtualization fails KVM_CREATE_VM, and a nested Intel VMX host can accept
 * the VM and then refuse the guest entry itself with KVM_EXIT_FAIL_ENTRY
 * ("VM-entry failure due to invalid guest state").  Boot a two-instruction
 * stub through the real entry path and require it to exit through the test
 * port; callers fall back to QEMU when that does not work. */
static int kvm_check(void) {
    enum { PROBE_ADDR = 0x8000, PROBE_RAM = 1u << 20 };
    static const uint8_t stub[] = {
        0xB0, 0x01,             /* mov $1, %al                */
        0xE6, TEST_EXIT_PORT,   /* out %al, test-exit port    */
        0xF4,                   /* hlt                        */
    };
    int kfd = -1, vm = -1, vcpu = -1, run_size = 0, result = 1;
    void *mem = MAP_FAILED, *runp = MAP_FAILED;

    kfd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kfd < 0) return 1;
    if (ioctl(kfd, KVM_GET_API_VERSION, 0) != KVM_API_VERSION) goto done;
    vm = ioctl(kfd, KVM_CREATE_VM, 0);
    if (vm < 0) goto done;

    mem = mmap(NULL, PROBE_RAM, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) goto done;
    memset(mem, 0, PROBE_RAM);
    memcpy((uint8_t *)mem + PROBE_ADDR, stub, sizeof stub);

    struct kvm_userspace_memory_region region;
    memset(&region, 0, sizeof region);
    region.slot = 0;
    region.guest_phys_addr = 0;
    region.memory_size = PROBE_RAM;
    region.userspace_addr = (uint64_t)(uintptr_t)mem;
    if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &region) < 0) goto done;

    vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
    if (vcpu < 0) goto done;
    run_size = ioctl(kfd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (run_size < (int)sizeof(struct kvm_run)) goto done;
    runp = mmap(NULL, (size_t)run_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                vcpu, 0);
    if (runp == MAP_FAILED) goto done;

    {
        size_t csize = sizeof(struct kvm_cpuid2) +
                       256 * sizeof(struct kvm_cpuid_entry2);
        struct kvm_cpuid2 *cpuid = xmalloc(csize);
        cpuid->nent = 256;
        int crc = ioctl(kfd, KVM_GET_SUPPORTED_CPUID, cpuid);
        if (crc == 0) crc = ioctl(vcpu, KVM_SET_CPUID2, cpuid);
        free(cpuid);
        if (crc < 0) goto done;
    }
    if (program_entry_state(vcpu, PROBE_ADDR, MB2_ADDR) < 0) goto done;
    if (ioctl(vcpu, KVM_RUN, 0) < 0) goto done;
    if (((struct kvm_run *)runp)->exit_reason == KVM_EXIT_IO &&
        ((struct kvm_run *)runp)->io.port == TEST_EXIT_PORT &&
        ((struct kvm_run *)runp)->io.direction == KVM_EXIT_IO_OUT)
        result = 0;

done:
    if (runp != MAP_FAILED) munmap(runp, (size_t)run_size);
    if (mem != MAP_FAILED) munmap(mem, PROBE_RAM);
    if (vcpu >= 0) close(vcpu);
    if (vm >= 0) close(vm);
    close(kfd);
    return result;
}

static void run_guest(struct vcpu *self);

static void *vcpu_thread(void *arg) {
    run_guest((struct vcpu *)arg);
    return NULL;
}

static void on_usr1(int sig) { (void)sig; }

static void run_guest(struct vcpu *self) {
    vcpu_fd = self->fd;
    run = self->run;
    cur_id = self->id;
    if (cur_id == 0) last_activity = now_ms();
    while (!stop) {
        if (ioctl(vcpu_fd, KVM_RUN, 0) < 0) {
            if (errno == EINTR) {
                if (stop) return;
                if (cur_id != 0) continue;
                /* The periodic alarm wakes even a guest that spins with no
                 * VM exits; no serial/disk activity for the timeout means it
                 * is idle, halted or wedged, so stop it here as well. */
                poll_stdin();
                if (timeout_sec &&
                    now_ms() - last_activity > timeout_sec * 1000ULL) {
                    fprintf(stderr, "spiral-vm: guest idle for %u s, stopping\n",
                            timeout_sec);
                    exit_code = 124;
                    return;
                }
                continue;
            }
            if (errno == EAGAIN) {
                /* An AP that has not received INIT/SIPI yet is simply not
                 * runnable; wait for the guest to start it. */
                usleep(1000);
                continue;
            }
            fprintf(stderr, "spiral-vm: vCPU %d KVM_RUN: %s\n", cur_id,
                    strerror(errno));
            exit_code = 1;
            return;
        }

        __atomic_fetch_add(&kvm_runs, 1, __ATOMIC_RELAXED);
        if (!vm_start_ms) vm_start_ms = now_ms();
        switch (run->exit_reason) {
        case KVM_EXIT_IO:
            __atomic_fetch_add(&io_exits, 1, __ATOMIC_RELAXED);
            pthread_mutex_lock(&dev_lock);
            handle_io();
            pthread_mutex_unlock(&dev_lock);
            if (cur_id == 0) poll_stdin();
            break;
        case KVM_EXIT_MMIO:
            __atomic_fetch_add(&mmio_exits, 1, __ATOMIC_RELAXED);
            pthread_mutex_lock(&dev_lock);
            handle_mmio();
            pthread_mutex_unlock(&dev_lock);
            break;
        case KVM_EXIT_HLT:
            __atomic_fetch_add(&hlt_exits, 1, __ATOMIC_RELAXED);
            if (cur_id == 0) poll_stdin();
            usleep(500);
            if (cur_id != 0) continue;
            if (timeout_sec && now_ms() - last_activity > timeout_sec * 1000ULL) {
                fprintf(stderr, "spiral-vm: guest idle for %u s, stopping\n",
                        timeout_sec);
                exit_code = 124;
                return;
            }
            break;
        case KVM_EXIT_IRQ_WINDOW_OPEN:
        case KVM_EXIT_DEBUG:
            break;
        case KVM_EXIT_SHUTDOWN:
            fprintf(stderr, "spiral-vm: guest shutdown (triple fault)\n");
            exit_code = 1;
            return;
        case KVM_EXIT_FAIL_ENTRY: {
            unsigned long long reason =
                (unsigned long long)run->fail_entry.hardware_entry_failure_reason;
            fprintf(stderr, "spiral-vm: vCPU entry failed (0x%llx)", reason);
            /* Bit 31 marks a VM-entry failure; the low bits are the exit
             * reason, and 0x21 is "invalid guest state". */
            if ((reason & 0x80000000ULL) && (reason & 0xFFFFu) == 0x21)
                fprintf(stderr, ": the host rejected the guest's initial CPU "
                                "state (nested Intel VMX checks more than AMD SVM)");
            fprintf(stderr, "\nspiral-vm: this host cannot enter a guest; run "
                            "the self-tests with SPIRAL_MACHINE=qemu\n");
            exit_code = 1;
            return;
        }
        case KVM_EXIT_INTERNAL_ERROR: {
            struct kvm_regs r;
            struct kvm_sregs s;
            fprintf(stderr, "spiral-vm: KVM internal error 0x%x",
                    run->internal.suberror);
            if (ioctl(vcpu_fd, KVM_GET_REGS, &r) == 0 &&
                ioctl(vcpu_fd, KVM_GET_SREGS, &s) == 0)
                fprintf(stderr, " at rip=%08llx cs=%04x base=%08llx "
                                "cr0=%08llx",
                        (unsigned long long)r.rip, (unsigned)s.cs.selector,
                        (unsigned long long)s.cs.base,
                        (unsigned long long)s.cr0);
            /* suberror 1 is KVM_INTERNAL_ERROR_EMULATION; the numbers in
             * data[] are diagnostics only, so print them rather than
             * dereferencing anything the host handed over. */
            if (run->internal.suberror == 1)
                for (unsigned i = 0; i < run->internal.ndata && i < 4; i++)
                    fprintf(stderr, " d%u=%llx", i,
                            (unsigned long long)run->internal.data[i]);
            fprintf(stderr, "\n");
            exit_code = 1;
            return;
        }
        case KVM_EXIT_SYSTEM_EVENT:
            exit_code = 0;
            return;
        default:
            fprintf(stderr, "spiral-vm: unexpected KVM exit %u\n",
                    run->exit_reason);
            exit_code = 1;
            return;
        }
    }
}

/* -------------------------------------------------------------------- main */

static void on_signal(int sig) {
    if (sig == SIGALRM) return;   /* just interrupt KVM_RUN for the timeout */
    stop = true;
}

int main(int argc, char **argv) {
    const char *kernel = NULL;
    bool want_serial = true;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(a, "-kernel") && i + 1 < argc) {
            kernel = argv[++i];
        } else if (!strcmp(a, "-m") && i + 1 < argc) {
            uint64_t v = parse_size(argv[++i]);
            if (v) ram_mib = (v + 1024 * 1024 - 1) / (1024 * 1024);
        } else if (!strcmp(a, "--ram") && i + 1 < argc) {
            ram_mib = strtoull(argv[++i], NULL, 0);
        } else if (!strcmp(a, "-serial") && i + 1 < argc) {
            const char *s = argv[++i];
            want_serial = strcmp(s, "none") != 0;
            if (!want_serial) die("this machine always uses the serial console");
        } else if (!strcmp(a, "-display") && i + 1 < argc) {
            i++;
        } else if (!strcmp(a, "-no-reboot")) {
            /* the guest powers off through ACPI; nothing to translate */
        } else if (!strcmp(a, "-nic") && i + 1 < argc) {
            i++;
            fprintf(stderr, "spiral-vm: -nic %s: no Ethernet model is attached; "
                            "the kernel reports no adapter\n", argv[i]);
        } else if (!strcmp(a, "-object") && i + 1 < argc) {
            parse_object(argv[++i]);
        } else if (!strcmp(a, "-device") && i + 1 < argc) {
            const char *d = argv[++i];
            if (strstr(d, "ivshmem")) ivshmem_on = true;
        } else if (!strcmp(a, "--ivshmem") && i + 1 < argc) {
            const char *p = argv[++i];
            if (strlen(p) >= sizeof ivshmem_path) die("ivshmem path too long");
            strncpy(ivshmem_path, p, sizeof ivshmem_path - 1);
            ivshmem_on = true;
        } else if (!strcmp(a, "-drive") && i + 1 < argc) {
            parse_drive(argv[++i]);
        } else if (!strcmp(a, "--disk") && i + 1 < argc) {
            set_disk(argv[++i]);
        } else if (!strcmp(a, "--boot-disk") && i + 1 < argc) {
            set_boot_disk(argv[++i]);
        } else if (!strcmp(a, "--usb-keys")) {
            usb_keys = true;
        } else if ((!strcmp(a, "-smp") || !strcmp(a, "--smp")) && i + 1 < argc) {
            const char *v = argv[++i];
            const char *eq = strchr(v, '=');
            unsigned n = (unsigned)strtoul(eq ? eq + 1 : v, NULL, 0);
            if (n < 1) n = 1;
            if (n > 8) n = 8;
            ncpu = (int)n;
        } else if (!strcmp(a, "--timeout") && i + 1 < argc) {
            timeout_sec = (unsigned)strtoul(argv[++i], NULL, 0);
        } else if (!strcmp(a, "--check-kvm")) {
            return kvm_check();
        } else if (a[0] == '-') {
            die("unknown option %s (try --help)", a);
        } else if (!kernel) {
            kernel = a;
        } else {
            die("unexpected argument %s", a);
        }
    }
    if (kernel && boot_from_disk)
        die("-kernel and --boot-disk are mutually exclusive");
    if (!kernel && !boot_from_disk)
        die("no kernel image (use -kernel FILE, --boot-disk FILE or --help)");

    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    /* No SA_RESTART: the alarm must make a blocked KVM_RUN return EINTR. */
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        sigaction(SIGALRM, &sa, NULL);
        struct itimerval it;
        it.it_interval.tv_sec = 0;
        it.it_interval.tv_usec = 500000;
        it.it_value = it.it_interval;
        setitimer(ITIMER_REAL, &it, NULL);
    }

    ram_alloc();
    uint32_t entry = 0;
    if (boot_from_disk) {
        bios_ivt_install();     /* IVT + one hlt stub per BIOS service */
        bios_serial_mirror = getenv("SPIRAL_VM_BIOS_SERIAL") != NULL;
    } else {
        load_elf(kernel, &entry);
    }
    build_acpi();
    uint32_t mb2_size = 0;
    build_mb2(&mb2_size);
    pci_build();
    xhci_ports_init();
    disk_open();
    if (boot_from_disk) {
        if (disk_fd < 0) die("cannot open boot disk %s", disk_path);
        ssize_t got = pread(disk_fd, ram + 0x7C00, 512, 0);
        if (got != 512)
            die("cannot read the MBR from %s: %s", disk_path, strerror(errno));
        fprintf(stderr, "spiral-vm: MBR %02x%02x%02x%02x... loaded at 0000:7C00\n",
                ram[0x7C00], ram[0x7C01], ram[0x7C02], ram[0x7C03]);
    }
    ivshmem_open();

    if (disk_fd < 0)
        fprintf(stderr, "spiral-vm: no disk attached; /home is volatile\n");

    terminal_setup();
    atexit(terminal_restore);
    int status = 0;
    kvm_init(entry, MB2_ADDR);
    if (boot_from_disk)
        fprintf(stderr, "spiral-vm: boot disk %s, %lu MiB, %d vCPU%s, "
                        "real-mode MBR at 0000:7C00, %lu sectors\n",
                disk_path, (unsigned long)ram_mib, ncpu,
                ncpu == 1 ? "" : "s", (unsigned long)disk_sectors);
    else
        fprintf(stderr, "spiral-vm: %s, %lu MiB, %d vCPU%s, entry %08x, "
                        "Multiboot 2 at %08x\n",
                kernel, (unsigned long)ram_mib, ncpu, ncpu == 1 ? "" : "s",
                entry, MB2_ADDR);
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_usr1;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;                 /* no SA_RESTART: wakes KVM_RUN */
        sigaction(SIGUSR1, &sa, NULL);
    }
    for (int i = 1; i < ncpu; i++)
        if (pthread_create(&vcpu_tab[i].thread, NULL, vcpu_thread,
                           &vcpu_tab[i]) != 0)
            die("cannot start vCPU %d", i);

    run_guest(&vcpu_tab[0]);
    stop = 1;
    for (int i = 1; i < ncpu; i++)
        pthread_kill(vcpu_tab[i].thread, SIGUSR1);
    for (int i = 1; i < ncpu; i++)
        pthread_join(vcpu_tab[i].thread, NULL);
    status = exit_code;
    terminal_restore();

    if (serial_has_data())
        fprintf(stderr, "spiral-vm: %lu unread serial byte(s)\n",
                (unsigned long)((serial_rx_head + sizeof serial_rx -
                                 serial_rx_tail) % sizeof serial_rx));
    return status;
}
