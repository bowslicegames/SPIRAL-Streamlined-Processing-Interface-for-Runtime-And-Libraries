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
static int vcpu_fd = -1;
static struct kvm_run *run;

static bool stop;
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
        "\n"
        "  -kernel FILE          Multiboot 2 image (also accepted positionally)\n"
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
        "  --check-kvm           exit 0 only if /dev/kvm can create a VM\n"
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

    /* MADT: one local APIC and one IOAPIC; the kernel boots on the PIC. */
    uint8_t *madt = ram + MADT_ADDR;
    acpi_header(madt, "APIC", 56, 4, "SPIRALMADT");
    wr32(madt + 36, 0xFEE00000);          /* local APIC */
    wr32(madt + 40, 1);                   /* PC-AT compatible */
    madt[44] = 1;                         /* IOAPIC entry */
    madt[45] = 12;
    madt[46] = 0;                         /* IOAPIC id */
    wr32(madt + 48, 0xFEC00000);
    wr32(madt + 52, 0);                   /* GSI base */
    acpi_checksum(madt, 56);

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

#define PCI_DEVS 4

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
    const char firmware[] = "1.0.next";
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

static void io_out(uint16_t port, uint32_t value) {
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

/* ---------------------------------------------------------------- KVM setup */

static void kvm_ioctl(int fd, unsigned long req, void *arg, const char *what) {
    if (ioctl(fd, req, arg) < 0)
        die("%s: %s", what, strerror(errno));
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

    unsigned long tss = 0xFFFBD000UL;
    kvm_ioctl(vm_fd, KVM_SET_TSS_ADDR, (void *)tss, "KVM_SET_TSS_ADDR");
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

    vcpu_fd = ioctl(vm_fd, KVM_CREATE_VCPU, 0);
    if (vcpu_fd < 0) die("KVM_CREATE_VCPU: %s", strerror(errno));
    int run_size = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (run_size < (int)sizeof(struct kvm_run)) die("KVM run size is too small");
    run = mmap(NULL, (size_t)run_size, PROT_READ | PROT_WRITE, MAP_SHARED,
               vcpu_fd, 0);
    if (run == MAP_FAILED) die("cannot map the KVM run page: %s", strerror(errno));

    /* Use the host CPU's supported CPUID, so long mode, NX, APIC and FXSAVE
     * are exactly the features the host offers. */
    size_t cpuid_size = sizeof(struct kvm_cpuid2) +
                        256 * sizeof(struct kvm_cpuid_entry2);
    struct kvm_cpuid2 *cpuid = xmalloc(cpuid_size);
    cpuid->nent = 256;
    if (ioctl(kvm_fd, KVM_GET_SUPPORTED_CPUID, cpuid) < 0)
        die("KVM_GET_SUPPORTED_CPUID: %s", strerror(errno));
    if (ioctl(vcpu_fd, KVM_SET_CPUID2, cpuid) < 0)
        die("KVM_SET_CPUID2: %s", strerror(errno));
    free(cpuid);

    struct kvm_sregs sregs;
    memset(&sregs, 0, sizeof sregs);
    kvm_ioctl(vcpu_fd, KVM_GET_SREGS, &sregs, "KVM_GET_SREGS");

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

    sregs.cs = code;
    sregs.ss = sregs.ds = sregs.es = sregs.fs = sregs.gs = data;
    sregs.tr.unusable = 1;
    sregs.ldt.unusable = 1;
    sregs.cr0 = 0x11;                /* PE + ET: protected mode, paging off */
    sregs.cr3 = 0;
    sregs.cr4 = 0;
    sregs.efer = 0;
    kvm_ioctl(vcpu_fd, KVM_SET_SREGS, &sregs, "KVM_SET_SREGS");

    struct kvm_regs regs;
    memset(&regs, 0, sizeof regs);
    regs.rip = entry;
    regs.rflags = 0x02;              /* reserved bit 1, interrupts off */
    regs.rax = 0x36D76289;           /* Multiboot 2 boot magic */
    regs.rbx = mb2_addr;
    regs.rsp = 0;
    kvm_ioctl(vcpu_fd, KVM_SET_REGS, &regs, "KVM_SET_REGS");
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

/* A capability probe, not a permission probe: /dev/kvm can be openable while
 * the host has no nested virtualization, in which case KVM_CREATE_VM fails. */
static int kvm_check(void) {
    int fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (fd < 0) return 1;
    if (ioctl(fd, KVM_GET_API_VERSION, 0) != KVM_API_VERSION) {
        close(fd);
        return 1;
    }
    int vm = ioctl(fd, KVM_CREATE_VM, 0);
    if (vm < 0) {
        close(fd);
        return 1;
    }
    close(vm);
    close(fd);
    return 0;
}

static void run_guest(void) {
    last_activity = now_ms();
    while (!stop) {
        if (ioctl(vcpu_fd, KVM_RUN, 0) < 0) {
            if (errno == EINTR) {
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
            fprintf(stderr, "spiral-vm: KVM_RUN: %s\n", strerror(errno));
            exit_code = 1;
            return;
        }

        kvm_runs++;
        if (!vm_start_ms) vm_start_ms = now_ms();
        switch (run->exit_reason) {
        case KVM_EXIT_IO:
            io_exits++;
            handle_io();
            poll_stdin();
            break;
        case KVM_EXIT_MMIO:
            mmio_exits++;
            handle_mmio();
            break;
        case KVM_EXIT_HLT:
            hlt_exits++;
            poll_stdin();
            usleep(500);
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
        case KVM_EXIT_FAIL_ENTRY:
            fprintf(stderr, "spiral-vm: vCPU entry failed (0x%llx)\n",
                    (unsigned long long)run->fail_entry.hardware_entry_failure_reason);
            exit_code = 1;
            return;
        case KVM_EXIT_INTERNAL_ERROR:
            fprintf(stderr, "spiral-vm: KVM internal error 0x%x\n",
                    run->internal.suberror);
            exit_code = 1;
            return;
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
    if (!kernel) die("no kernel image (use -kernel FILE or --help)");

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
    load_elf(kernel, &entry);
    build_acpi();
    uint32_t mb2_size = 0;
    build_mb2(&mb2_size);
    pci_build();
    disk_open();
    ivshmem_open();

    if (disk_fd < 0)
        fprintf(stderr, "spiral-vm: no disk attached; /home is volatile\n");

    terminal_setup();
    atexit(terminal_restore);
    int status = 0;
    kvm_init(entry, MB2_ADDR);
    fprintf(stderr, "spiral-vm: %s, %lu MiB, entry %08x, Multiboot 2 at %08x\n",
            kernel, (unsigned long)ram_mib, entry, MB2_ADDR);
    run_guest();
    status = exit_code;
    terminal_restore();

    if (serial_has_data())
        fprintf(stderr, "spiral-vm: %lu unread serial byte(s)\n",
                (unsigned long)((serial_rx_head + sizeof serial_rx -
                                 serial_rx_tail) % sizeof serial_rx));
    return status;
}
