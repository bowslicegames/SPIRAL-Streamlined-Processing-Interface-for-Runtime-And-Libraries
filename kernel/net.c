/* Spiral - Ethernet, ARP, IPv4 and ICMP
 *
 * Two backends are probed on the PCI bus: an Intel 82540EM (e1000), the
 * adapter QEMU wires up for a default `-nic user`, and a Realtek RTL8139,
 * common on real hardware.  Both drive the same Ethernet/ARP/IP stack by
 * polling: `net_poll()` consumes the receive ring, and every blocking
 * operation pumps it while it waits.  There is no IRQ handler, so the stack
 * does not depend on interrupt routing.
 *
 * Layering is deliberately flat: NIC -> Ethernet -> ARP -> IPv4 ->
 * ICMP/UDP/TCP.  Each send builds its own frame on the stack and the driver
 * copies it into a descriptor/ring buffer before handing it to the device, so
 * a receive-path reply cannot clobber an in-flight transmit.
 */
#include "net_internal.h"
#include "firewall.h"
#include "net6.h"
#include "pci.h"

/* ---------------------------------------------------------------- byte order */

static inline uint16_t be16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
static inline uint32_t be32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
}

/* ---------------------------------------------------------------- structures */

typedef struct __attribute__((packed)) {
    uint8_t  dst[6], src[6];
    uint16_t type;
} eth_hdr_t;

typedef struct __attribute__((packed)) {
    uint16_t htype, ptype;
    uint8_t  hlen, plen;
    uint16_t op;
    uint8_t  sha[6], spa[4], tha[6], tpa[4];
} arp_pkt_t;

typedef struct __attribute__((packed)) {
    uint8_t  vihl, tos;
    uint16_t total, id, frag;
    uint8_t  ttl, proto;
    uint16_t csum;
    uint8_t  src[4], dst[4];
} ip_hdr_t;

typedef struct __attribute__((packed)) {
    uint8_t  type, code;
    uint16_t csum;
    uint16_t id, seq;
} icmp_hdr_t;

#define ETH_ARP  0x0806
#define ETH_IP   0x0800
#define ETH_IP6  0x86DD
#define ARP_REQ  1
#define ARP_REPLY 2

/* ---------------------------------------------------------------- checksums */

static uint32_t csum_partial(uint32_t sum, const void *data, size_t len) {
    const uint8_t *p = data;
    while (len > 1) {
        sum += ((uint32_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len) sum += (uint32_t)p[0] << 8;
    return sum;
}

static uint16_t csum_fold(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)~sum;
}

uint16_t net_l4_checksum(const uint8_t src[4], const uint8_t dst[4], uint8_t proto,
                         const void *seg, size_t len) {
    uint32_t sum = 0;
    sum = csum_partial(sum, src, 4);
    sum = csum_partial(sum, dst, 4);
    sum += proto;
    sum += (uint16_t)len;
    sum = csum_partial(sum, seg, len);
    return csum_fold(sum);
}

/* --------------------------------------------------------------------- state */

static net_info_t ni;
static volatile uint8_t *nic_mmio;
static bool in_rx, in_poll;
static uint64_t last_link_ms;
static uint8_t arp_tx[64];
static uint16_t ip_id;

typedef struct {
    uint8_t  ip[4];
    uint8_t  mac[6];
    bool     valid;
    uint64_t seen;
} arp_entry_t;

static arp_entry_t arp_cache[8];
static int arp_next;

static bool ping_got;
static uint16_t ping_id, ping_wait_seq, ping_rtt_ms;
static uint64_t ping_sent_ms;

const net_info_t *net_info(void) { return &ni; }
net_info_t *net_info_mut(void) { return &ni; }
bool net_ready(void) { return ni.present; }

uint32_t net_random(void) {
    static uint32_t state = 0x9E3779B9u;
    state += (uint32_t)cpu_rdtsc() ^ (uint32_t)arch_ticks_ms();
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

static void net_sleep(uint32_t ms) {
    bool off = !(cpu_flags() & 0x200);
    if (off) cpu_sti();
    uint64_t end = arch_ticks_ms() + ms;
    while (arch_ticks_ms() < end) {
        net_poll();
        cpu_hlt();
    }
    if (off) cpu_cli();
}

/* ------------------------------------------------------------------- address */

bool net_parse_ip(const char *s, uint8_t out[4]) {
    if (!s) return false;
    int part = 0;
    while (part < 4) {
        if (!isdigit((unsigned char)*s)) return false;
        unsigned v = 0;
        int digits = 0;
        while (isdigit((unsigned char)*s)) {
            v = v * 10 + (unsigned)(*s - '0');
            if (++digits > 3 || v > 255) return false;
            s++;
        }
        out[part++] = (uint8_t)v;
        if (part < 4) {
            if (*s != '.') return false;
            s++;
        }
    }
    return *s == 0;
}

void net_format_ip(char *buf, size_t cap, const uint8_t ip[4]) {
    if (!cap) return;
    ksnprintf(buf, cap, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

static bool ip_is_zero(const uint8_t ip[4]) {
    return !(ip[0] | ip[1] | ip[2] | ip[3]);
}

static bool ip_equal(const uint8_t a[4], const uint8_t b[4]) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

static bool same_subnet(const uint8_t a[4], const uint8_t b[4]) {
    for (int i = 0; i < 4; i++)
        if ((a[i] ^ b[i]) & ni.mask[i]) return false;
    return true;
}

bool net_is_broadcast(const uint8_t ip[4]) {
    if (ip[0] == 255 && ip[1] == 255 && ip[2] == 255 && ip[3] == 255) return true;
    if (ip_is_zero(ni.mask)) return false;
    for (int i = 0; i < 4; i++)
        if ((ip[i] & ni.mask[i]) != (ni.ip[i] & ni.mask[i])) return false;
    for (int i = 0; i < 4; i++)
        if ((ip[i] | ni.mask[i]) != 0xFF) return false;
    return true;
}

/* ------------------------------------------------------------------ PCI/e1000 */

#define E1000_VENDOR 0x8086
#define E1000_DEVICE 0x100E

#define E1000_CTRL   0x0000
#define E1000_STATUS 0x0008
#define E1000_EERD   0x0014
#define E1000_ICR    0x00C0
#define E1000_IMC    0x00D8
#define E1000_RCTL   0x0100
#define E1000_TCTL   0x0400
#define E1000_RDBAL  0x2800
#define E1000_RDBAH  0x2804
#define E1000_RDLEN  0x2808
#define E1000_RDH    0x2810
#define E1000_RDT    0x2818
#define E1000_TDBAL  0x3800
#define E1000_TDBAH  0x3804
#define E1000_TDLEN  0x3808
#define E1000_TDH    0x3810
#define E1000_TDT    0x3818
#define E1000_RAL0   0x5400
#define E1000_RAH0   0x5404

#define E1000_CTRL_RST (1u << 26)
#define E1000_CTRL_SLU (1u << 6)

#define RX_DESC 32
#define TX_DESC 8

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint16_t length;
    uint16_t csum;
    uint8_t  status;
    uint8_t  errors;
    uint16_t special;
} e1000_rx_desc_t;

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint16_t length;
    uint8_t  cso;
    uint8_t  cmd;
    uint8_t  status;
    uint8_t  css;
    uint16_t special;
} e1000_tx_desc_t;

static e1000_rx_desc_t rx_desc[RX_DESC] __attribute__((aligned(16)));
static e1000_tx_desc_t tx_desc[TX_DESC] __attribute__((aligned(16)));
static uint8_t rx_buf[RX_DESC][2048] __attribute__((aligned(16)));
static uint8_t tx_buf[TX_DESC][2048] __attribute__((aligned(16)));
static uint32_t rx_tail, tx_head;

/* A second backend: the RTL8139 (Realtek) family is common on real
 * machines and has its own 8 KiB+16 receive ring.  The rest of the stack
 * (ARP/IP/TCP/HTTP) is identical, so one net_info_t describes either NIC. */
typedef enum { NIC_NONE = 0, NIC_E1000, NIC_RTL8139 } nic_kind_t;
static nic_kind_t nic_kind;
static uint16_t   nic_io;

#define RTL_VENDOR 0x10EC
#define RTL_DEVICE 0x8139

#define RTL_IDR0    0x00
#define RTL_TSD0    0x10
#define RTL_TSAD0   0x20
#define RTL_RBSTART 0x30
#define RTL_CR      0x37
#define RTL_CAPR    0x38
#define RTL_CBR     0x3A
#define RTL_IMR     0x3C
#define RTL_ISR     0x3E
#define RTL_TCR     0x40
#define RTL_RCR     0x44
#define RTL_CONFIG1 0x52
#define RTL_BMSR    0x64   /* Basic Mode Status: bit 2 is link status */

#define RTL_CR_RST (1u << 4)
#define RTL_CR_RE  (1u << 3)
#define RTL_CR_TE  (1u << 2)

#define RTL_RX_SIZE (8192u + 16u)
static uint8_t rtl_rx[RTL_RX_SIZE] __attribute__((aligned(16)));
static uint8_t rtl_tx[4][2048] __attribute__((aligned(16)));
static uint32_t rtl_rx_ptr;
static uint8_t  rtl_tx_next;

static inline uint8_t  ri8(uint16_t off) { return inb((uint16_t)(nic_io + off)); }
static inline uint16_t ri16(uint16_t off) { return inw((uint16_t)(nic_io + off)); }
static inline uint32_t ri32(uint16_t off) { return inl((uint16_t)(nic_io + off)); }
static inline void rw8(uint16_t off, uint8_t v) { outb((uint16_t)(nic_io + off), v); }
static inline void rw16(uint16_t off, uint16_t v) { outw((uint16_t)(nic_io + off), v); }
static inline void rw32(uint16_t off, uint32_t v) { outl((uint16_t)(nic_io + off), v); }

static inline uint32_t nic_read(uint32_t reg) {
    return *(volatile uint32_t *)(nic_mmio + reg);
}
static inline void nic_write(uint32_t reg, uint32_t v) {
    *(volatile uint32_t *)(nic_mmio + reg) = v;
}

#define NET_WINDOW 0xFFFF900000000000ULL

static void flush_tlb(void) {
    uint64_t cr3 = arch_read_cr3();
    __asm__ volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");
}

/* Map a 2 MiB-aligned physical range at `virt` for device access.  The e1000
 * BAR is 128 KiB and the kernel has no other user of this PML4 slot. */
static bool map_mmio(uint64_t virt, uint64_t phys) {
    uint64_t *pml4 = (uint64_t *)(arch_read_cr3() & 0x000FFFFFFFFFF000ULL);
    int i4 = (int)((virt >> 39) & 0x1FF);
    uint64_t *pdpt, *pd;
    if (!(pml4[i4] & 1)) {
        pdpt = page_alloc();
        pd = page_alloc();
        if (!pdpt || !pd) {
            if (pdpt) page_free(pdpt);
            if (pd) page_free(pd);
            return false;
        }
        memset(pdpt, 0, PAGE_SIZE);
        memset(pd, 0, PAGE_SIZE);
        pml4[i4] = (uint64_t)(uintptr_t)pdpt | 0x03;
        pdpt[0] = (uint64_t)(uintptr_t)pd | 0x03;
    } else {
        pdpt = (uint64_t *)(pml4[i4] & 0x000FFFFFFFFFF000ULL);
        int i3 = (int)((virt >> 30) & 0x1FF);
        if (!(pdpt[i3] & 1)) {
            pd = page_alloc();
            if (!pd) return false;
            memset(pd, 0, PAGE_SIZE);
            pdpt[i3] = (uint64_t)(uintptr_t)pd | 0x03;
        } else {
            pd = (uint64_t *)(pdpt[i3] & 0x000FFFFFFFFFF000ULL);
        }
    }
    uint64_t idx = (virt >> 21) & 0x1FF;
    pd[idx] = (phys & ~0x1FFFFFULL) | 0x9B;   /* P|RW|PWT|PCD|PS */
    flush_tlb();
    return true;
}

static uint16_t e1000_eeprom(uint8_t addr) {
    nic_write(E1000_EERD, ((uint32_t)addr << 8) | 1u);
    for (int i = 0; i < 100000; i++) {
        if (nic_read(E1000_EERD) & 2u) break;
        cpu_relax();
    }
    return (uint16_t)(nic_read(E1000_EERD) >> 16);
}

static void e1000_mac(void) {
    for (int i = 0; i < 3; i++) {
        uint16_t w = e1000_eeprom((uint8_t)i);
        ni.mac[i * 2] = (uint8_t)w;
        ni.mac[i * 2 + 1] = (uint8_t)(w >> 8);
    }
    bool zero = true, ones = true;
    for (int i = 0; i < 6; i++) {
        if (ni.mac[i]) zero = false;
        if (ni.mac[i] != 0xFF) ones = false;
    }
    if (zero || ones) {
        uint32_t ral = nic_read(E1000_RAL0), rah = nic_read(E1000_RAH0);
        ni.mac[0] = (uint8_t)ral;
        ni.mac[1] = (uint8_t)(ral >> 8);
        ni.mac[2] = (uint8_t)(ral >> 16);
        ni.mac[3] = (uint8_t)(ral >> 24);
        ni.mac[4] = (uint8_t)rah;
        ni.mac[5] = (uint8_t)(rah >> 8);
    }
}

static bool e1000_send(const void *data, size_t len);
static bool rtl_send(const void *data, size_t len);
static void eth_input(const uint8_t *frame, size_t len);

bool net_link_send(const void *data, size_t len) {
    return nic_kind == NIC_RTL8139 ? rtl_send(data, len) : e1000_send(data, len);
}

static bool e1000_send(const void *data, size_t len) {
    if (!ni.present || len > 1514) return false;
    uint32_t i = tx_head;
    for (int spin = 0; spin < 200000 && !(tx_desc[i].status & 1u); spin++) cpu_relax();
    if (!(tx_desc[i].status & 1u)) { ni.tx_errors++; return false; }
    memcpy(tx_buf[i], data, len);
    tx_desc[i].addr = (uint64_t)(uintptr_t)tx_buf[i];
    tx_desc[i].length = (uint16_t)len;
    tx_desc[i].cso = 0;
    tx_desc[i].cmd = 0x0B;              /* EOP | IFCS | RS */
    tx_desc[i].status = 0;
    tx_head = (i + 1) % TX_DESC;
    nic_write(E1000_TDT, tx_head);
    for (int spin = 0; spin < 400000 && !(tx_desc[i].status & 1u); spin++) cpu_relax();
    if (!(tx_desc[i].status & 1u)) { ni.tx_errors++; return false; }
    ni.tx_packets++;
    ni.tx_bytes += len;
    return true;
}

static bool e1000_init(void) {
    nic_write(E1000_IMC, 0xFFFFFFFFu);
    (void)nic_read(E1000_ICR);
    nic_write(E1000_CTRL, nic_read(E1000_CTRL) | E1000_CTRL_RST);
    for (int i = 0; i < 1000000 && (nic_read(E1000_CTRL) & E1000_CTRL_RST); i++)
        cpu_relax();
    nic_write(E1000_IMC, 0xFFFFFFFFu);
    (void)nic_read(E1000_ICR);

    e1000_mac();

    memset(rx_desc, 0, sizeof rx_desc);
    memset(tx_desc, 0, sizeof tx_desc);
    for (int i = 0; i < RX_DESC; i++) {
        rx_desc[i].addr = (uint64_t)(uintptr_t)rx_buf[i];
        rx_desc[i].status = 0;
    }
    for (int i = 0; i < TX_DESC; i++) {
        tx_desc[i].addr = (uint64_t)(uintptr_t)tx_buf[i];
        tx_desc[i].status = 1;          /* idle */
    }
    rx_tail = 0;
    tx_head = 0;

    nic_write(E1000_RDBAL, (uint32_t)(uintptr_t)rx_desc);
    nic_write(E1000_RDBAH, (uint32_t)((uint64_t)(uintptr_t)rx_desc >> 32));
    nic_write(E1000_RDLEN, (uint32_t)(RX_DESC * sizeof(e1000_rx_desc_t)));
    nic_write(E1000_RDH, 0);
    nic_write(E1000_RDT, RX_DESC - 1);
    nic_write(E1000_TDBAL, (uint32_t)(uintptr_t)tx_desc);
    nic_write(E1000_TDBAH, (uint32_t)((uint64_t)(uintptr_t)tx_desc >> 32));
    nic_write(E1000_TDLEN, (uint32_t)(TX_DESC * sizeof(e1000_tx_desc_t)));
    nic_write(E1000_TDH, 0);
    nic_write(E1000_TDT, 0);

    /* Accept everything, verify Ethernet CRCs, 2048-byte buffers. */
    nic_write(E1000_RCTL, 0x0400801Au);
    /* Enable, pad short frames, standard collision and inter-frame spacing. */
    nic_write(E1000_TCTL, 0x0004010Au);
    nic_write(E1000_CTRL, nic_read(E1000_CTRL) | E1000_CTRL_SLU);
    for (int i = 0; i < 10000; i++) {
        if (nic_read(E1000_STATUS) & 2u) break;
        cpu_relax();
    }
    ni.link_up = (nic_read(E1000_STATUS) & 2u) != 0;
    return true;
}

/* ------------------------------------------------------------- rtl8139 */

static void rtl_mac(void) {
    for (int i = 0; i < 6; i++) ni.mac[i] = ri8((uint16_t)(RTL_IDR0 + i));
    bool zero = true, ones = true;
    for (int i = 0; i < 6; i++) {
        if (ni.mac[i]) zero = false;
        if (ni.mac[i] != 0xFF) ones = false;
    }
    if (zero || ones) {
        static const uint8_t fallback[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
        memcpy(ni.mac, fallback, 6);
    }
}

static bool rtl_link_up(void) {
    /* BMSR bit 2 (Link Status) is the PHY's current link state; unlike the
     * old unconditional flag this reports an unplugged cable as down. */
    return (ri16(RTL_BMSR) & (1u << 2)) != 0;
}

static bool rtl_init(void) {
    rw8(RTL_CONFIG1, 0x00);          /* not in low-power mode */
    rw8(RTL_CR, RTL_CR_RST);
    for (int i = 0; i < 200000 && (ri8(RTL_CR) & RTL_CR_RST); i++) io_wait();
    if (ri8(RTL_CR) & RTL_CR_RST) return false;

    rw16(RTL_IMR, 0);
    rw16(RTL_ISR, 0xFFFF);
    rtl_mac();

    rtl_rx_ptr = 0;
    rtl_tx_next = 0;
    memset(rtl_rx, 0, sizeof rtl_rx);
    memset(rtl_tx, 0, sizeof rtl_tx);

    rw32(RTL_TCR, 0x03000700);
    rw32(RTL_RCR, 0x0000000F);       /* 8K+16 ring (no wrap), accept all */
    rw32(RTL_RBSTART, (uint32_t)(uintptr_t)rtl_rx);
    /* CAPR holds the last-read offset minus 16; QEMU (and the datasheet)
     * add 16 when it latches the register, so 0 would mean a read pointer
     * of 16 and only 16 free bytes.  Ring-size - 16 maps to offset 0. */
    rw16(RTL_CAPR, (uint16_t)(8192 - 16));
    for (int i = 0; i < 4; i++) rw32((uint16_t)(RTL_TSD0 + i * 4), 0);

    rw8(RTL_CR, RTL_CR_RE | RTL_CR_TE);
    for (int i = 0; i < 10000; i++) io_wait();
    ni.link_up = rtl_link_up();
    return true;
}

static bool rtl_send(const void *data, size_t len) {
    if (!ni.present || nic_kind != NIC_RTL8139 || len > 1514) return false;
    uint8_t slot = rtl_tx_next;
    uint32_t base = (uint32_t)(uintptr_t)rtl_tx[slot];
    memcpy(rtl_tx[slot], data, len);
    rw32((uint16_t)(RTL_TSAD0 + slot * 4), base);
    /* The size field hands the descriptor to the NIC; TOK (bit 15) comes
     * back when the frame has been transmitted.  OWN (bit 13) is driven by
     * the controller, not by the host. */
    rw32((uint16_t)(RTL_TSD0 + slot * 4), (uint32_t)(len & 0x1FFF));
    uint32_t tsd = (uint16_t)(RTL_TSD0 + slot * 4);
    for (int spin = 0; spin < 4000000; spin++) {
        uint32_t v = ri32((uint16_t)tsd);
        if (v & (1u << 15)) break;          /* TOK: transmitted */
        if (v & (1u << 14)) break;          /* TUN: underrun */
        cpu_relax();
    }
    uint32_t v = ri32((uint16_t)tsd);
    if (!(v & (1u << 15))) { ni.tx_errors++; return false; }
    rtl_tx_next = (uint8_t)((slot + 1) % 4);
    ni.tx_packets++;
    ni.tx_bytes += len;
    return true;
}

static void rtl_poll(void) {
    if (!ni.present || nic_kind != NIC_RTL8139 || in_rx) return;
    in_rx = true;
    for (int guard = 0; guard < 64; guard++) {
        uint16_t cbr = ri16(RTL_CBR);
        if (cbr == (uint16_t)rtl_rx_ptr) break;
        uint32_t p = rtl_rx_ptr & 8191u;
        uint16_t status = (uint16_t)(rtl_rx[p] | (rtl_rx[(p + 1) & 8191u] << 8));
        uint16_t len = (uint16_t)(rtl_rx[(p + 2) & 8191u] |
                                  (rtl_rx[(p + 3) & 8191u] << 8));
        if (!(status & 1u) || len < 4 || len > RTL_RX_SIZE) {
            ni.rx_dropped++;
            rtl_rx_ptr = (rtl_rx_ptr + 4) & ~3u;
            if (rtl_rx_ptr >= 8192) rtl_rx_ptr -= 8192;
            rw16(RTL_CAPR, (uint16_t)(rtl_rx_ptr - 16));
            continue;
        }
        uint16_t flen = (uint16_t)(len - 4);   /* strip the Ethernet CRC */
        if (flen >= 14 && flen <= NET_FRAME_MAX) {
            uint8_t frame[NET_FRAME_MAX];
            for (uint16_t i = 0; i < flen; i++)
                frame[i] = rtl_rx[(p + 4 + i) & 8191u];
            ni.rx_packets++;
            ni.rx_bytes += flen;
            eth_input(frame, flen);
        } else {
            ni.rx_dropped++;
        }
        rtl_rx_ptr = (rtl_rx_ptr + 4 + len + 3) & ~3u;
        if (rtl_rx_ptr >= 8192) rtl_rx_ptr -= 8192;
        rw16(RTL_CAPR, (uint16_t)(rtl_rx_ptr - 16));
    }
    in_rx = false;
}

/* Find either backend on the PCI bus.  The first matching function wins:
 * an Intel 82540EM (e1000) or a Realtek RTL8139.  Both are real adapter
 * families, so this is not a test-machine-only path. */
static bool nic_probe(void) {
    /* pci_init() has already enumerated every bus, through ECAM when ACPI
     * provides it, so a NIC behind a bridge or on a high bus is visible. */
    const pci_dev_t *d = pci_find_id(E1000_VENDOR, E1000_DEVICE, 0);
    if (d && !d->bar_io[0] && d->bar_phys[0]) {
        uint64_t phys = d->bar_phys[0];
        pci_enable(d, false, true, true);       /* memory + bus master */
        ni.irq = d->irq;
        ni.vendor = E1000_VENDOR;
        ni.device = E1000_DEVICE;
        uint64_t virt = NET_WINDOW + (phys & 0x1FFFFFULL);
        if (!map_mmio(NET_WINDOW, phys)) return false;
        nic_mmio = (volatile uint8_t *)virt;
        nic_kind = NIC_E1000;
        return true;
    }

    d = pci_find_id(RTL_VENDOR, RTL_DEVICE, 0);
    if (d && d->bar_io[0] && d->bar_phys[0] <= 0xFFFFu) {
        uint16_t io = (uint16_t)d->bar_phys[0];
        if (io && io != 0xFFFFu) {
            pci_enable(d, true, false, true);   /* I/O + bus master */
            ni.irq = d->irq;
            ni.vendor = RTL_VENDOR;
            ni.device = RTL_DEVICE;
            nic_io = io;
            nic_kind = NIC_RTL8139;
            return true;
        }
    }
    return false;
}

/* ----------------------------------------------------------------------- ARP */

static void arp_learn(const uint8_t ip[4], const uint8_t mac[6]) {
    if (ip_is_zero(ip)) return;
    if (mac[0] & 1) return;                    /* multicast/broadcast source */
    for (int i = 0; i < 8; i++) {
        if (arp_cache[i].valid && ip_equal(arp_cache[i].ip, ip)) {
            memcpy(arp_cache[i].mac, mac, 6);
            arp_cache[i].seen = arch_ticks_ms();
            return;
        }
    }
    int slot = -1;
    for (int i = 0; i < 8; i++) if (!arp_cache[i].valid) { slot = i; break; }
    if (slot < 0) { slot = arp_next; arp_next = (arp_next + 1) % 8; }
    memcpy(arp_cache[slot].ip, ip, 4);
    memcpy(arp_cache[slot].mac, mac, 6);
    arp_cache[slot].valid = true;
    arp_cache[slot].seen = arch_ticks_ms();
}

static bool arp_lookup(const uint8_t ip[4], uint8_t mac[6]) {
    for (int i = 0; i < 8; i++) {
        if (arp_cache[i].valid && ip_equal(arp_cache[i].ip, ip)) {
            memcpy(mac, arp_cache[i].mac, 6);
            arp_cache[i].seen = arch_ticks_ms();
            return true;
        }
    }
    return false;
}

static void arp_clear(void) {
    memset(arp_cache, 0, sizeof arp_cache);
    arp_next = 0;
}

static void arp_request(const uint8_t ip[4]) {
    eth_hdr_t *eth = (eth_hdr_t *)arp_tx;
    arp_pkt_t *arp = (arp_pkt_t *)(arp_tx + sizeof *eth);
    memset(arp_tx, 0, sizeof arp_tx);
    memset(eth->dst, 0xFF, 6);
    memcpy(eth->src, ni.mac, 6);
    eth->type = be16(ETH_ARP);
    arp->htype = be16(1);
    arp->ptype = be16(ETH_IP);
    arp->hlen = 6;
    arp->plen = 4;
    arp->op = be16(ARP_REQ);
    memcpy(arp->sha, ni.mac, 6);
    memcpy(arp->spa, ni.ip, 4);
    memcpy(arp->tpa, ip, 4);
    net_link_send(arp_tx, sizeof *eth + sizeof *arp);
}

static bool arp_resolve(const uint8_t ip[4], uint8_t mac[6], uint32_t timeout_ms) {
    if (arp_lookup(ip, mac)) { ni.arp_hits++; return true; }
    if (in_rx) { ni.arp_misses++; return false; }   /* cannot wait inside RX */
    ni.arp_misses++;
    for (int attempt = 0; attempt < 3; attempt++) {
        arp_request(ip);
        uint64_t end = arch_ticks_ms() + timeout_ms / 3;
        while (arch_ticks_ms() < end) {
            net_poll();
            if (arp_lookup(ip, mac)) return true;
            cpu_relax();
        }
    }
    return false;
}

static void arp_input(const uint8_t *pkt, size_t len) {
    if (len < sizeof(arp_pkt_t)) return;
    const arp_pkt_t *arp = (const arp_pkt_t *)pkt;
    if (be16(arp->htype) != 1 || be16(arp->ptype) != ETH_IP) return;
    if (arp->hlen != 6 || arp->plen != 4) return;
    arp_learn(arp->spa, arp->sha);
    uint16_t op = be16(arp->op);
    if (op != ARP_REQ) return;
    if (!ip_equal(arp->tpa, ni.ip)) return;

    eth_hdr_t *eth = (eth_hdr_t *)arp_tx;
    arp_pkt_t *out = (arp_pkt_t *)(arp_tx + sizeof *eth);
    memset(arp_tx, 0, sizeof arp_tx);
    memcpy(eth->dst, arp->sha, 6);
    memcpy(eth->src, ni.mac, 6);
    eth->type = be16(ETH_ARP);
    out->htype = be16(1);
    out->ptype = be16(ETH_IP);
    out->hlen = 6;
    out->plen = 4;
    out->op = be16(ARP_REPLY);
    memcpy(out->sha, ni.mac, 6);
    memcpy(out->spa, ni.ip, 4);
    memcpy(out->tha, arp->sha, 6);
    memcpy(out->tpa, arp->spa, 4);
    net_link_send(arp_tx, sizeof *eth + sizeof *out);
}

/* ---------------------------------------------------------------------- IPv4 */

static void ip_input(const uint8_t src_mac[6], const uint8_t *pkt, size_t len);

/* Packets addressed to our own address are looped back through the receive
 * path instead of the wire.  They are queued so a response generated while
 * processing one packet cannot overwrite it; net_poll drains the queue. */
#define LO_QUEUE 8
static uint8_t  lo_buf[LO_QUEUE][NET_FRAME_MAX];
static uint16_t lo_len[LO_QUEUE];
static int      lo_head, lo_tail;
static bool     lo_active;

static void lo_enqueue(const uint8_t *pkt, size_t len) {
    int next = (lo_tail + 1) % LO_QUEUE;
    if (next == lo_head) { ni.rx_dropped++; return; }
    memcpy(lo_buf[lo_tail], pkt, len);
    lo_len[lo_tail] = (uint16_t)len;
    lo_tail = next;
}

static void lo_poll(void) {
    if (lo_active) return;
    lo_active = true;
    while (lo_head != lo_tail) {
        uint16_t n = lo_len[lo_head];
        ni.rx_packets++;
        ni.rx_bytes += n;
        ip_input(ni.mac, lo_buf[lo_head], n);
        lo_head = (lo_head + 1) % LO_QUEUE;
    }
    lo_active = false;
}

bool net_ip_send(uint8_t proto, const uint8_t dst[4], const void *payload, size_t len) {
    if (!ni.present) return false;
    uint16_t sport = 0, dport = 0;
    if ((proto == NET_PROTO_UDP || proto == NET_PROTO_TCP) && len >= 4) {
        const uint8_t *p = payload;
        sport = (uint16_t)((p[0] << 8) | p[1]);
        dport = (uint16_t)((p[2] << 8) | p[3]);
    }
    if (!fw_check4(FW_DIR_OUT, proto, ni.ip, dst, sport, dport)) {
        ni.tx_errors++;
        return false;
    }
    size_t total = sizeof(ip_hdr_t) + len;
    if (sizeof(eth_hdr_t) + total > NET_FRAME_MAX) return false;

    /* A per-call frame: arp_resolve() below pumps the receive path, and an
     * inbound packet can call net_ip_send() again before this function sends.
     * A single static buffer would let that inner call overwrite this frame. */
    uint8_t frame[NET_FRAME_MAX];
    eth_hdr_t *eth = (eth_hdr_t *)frame;
    ip_hdr_t *ip = (ip_hdr_t *)(frame + sizeof *eth);
    memset(eth, 0, sizeof *eth);
    eth->type = be16(ETH_IP);
    memcpy(eth->src, ni.mac, 6);

    ip->vihl = 0x45;
    ip->tos = 0;
    ip->total = be16((uint16_t)total);
    ip->id = be16(++ip_id);
    ip->frag = 0;
    ip->ttl = 64;
    ip->proto = proto;
    ip->csum = 0;
    memcpy(ip->src, ni.ip, 4);
    memcpy(ip->dst, dst, 4);
    ip->csum = be16(csum_fold(csum_partial(0, ip, sizeof *ip)));
    memcpy((uint8_t *)ip + sizeof *ip, payload, len);

    if (ip_equal(dst, ni.ip)) {
        ni.tx_packets++;
        ni.tx_bytes += total;
        lo_enqueue((const uint8_t *)ip, total);
        return true;
    }

    if (net_is_broadcast(dst)) {
        memset(eth->dst, 0xFF, 6);
    } else {
        uint8_t hop[4], mac[6];
        if (same_subnet(dst, ni.ip)) memcpy(hop, dst, 4);
        else if (!ip_is_zero(ni.gw)) memcpy(hop, ni.gw, 4);
        else return false;
        if (!arp_resolve(hop, mac, 600)) return false;
        memcpy(eth->dst, mac, 6);
    }
    return net_link_send(frame, sizeof *eth + total);
}

static bool dst_is_us(const uint8_t dst[4]) {
    if (ip_equal(dst, ni.ip)) return true;
    if (net_is_broadcast(dst)) return true;
    return false;
}

static void icmp_input(const uint8_t src[4], const uint8_t *pkt, size_t len) {
    if (len < sizeof(icmp_hdr_t)) return;
    if (csum_fold(csum_partial(0, pkt, len)) != 0) { ni.rx_dropped++; return; }
    const icmp_hdr_t *in = (const icmp_hdr_t *)pkt;
    if (in->type == 0) {                         /* echo reply */
        if (be16(in->id) == ping_id && be16(in->seq) == ping_wait_seq) {
            ping_rtt_ms = (uint16_t)(arch_ticks_ms() - ping_sent_ms);
            ping_got = true;
        }
        return;
    }
    if (in->type != 8) return;                   /* only echo requests */
    if (fw_icmp_blocked()) return;
    static uint8_t reply[NET_FRAME_MAX - 34];
    if (len > sizeof reply) return;
    memcpy(reply, pkt, len);
    icmp_hdr_t *out = (icmp_hdr_t *)reply;
    out->type = 0;
    out->code = 0;
    out->csum = 0;
    out->csum = be16(csum_fold(csum_partial(0, reply, len)));
    net_ip_send(NET_PROTO_ICMP, src, reply, len);
}

static void ip_input(const uint8_t src_mac[6], const uint8_t *pkt, size_t len) {
    if (len < sizeof(ip_hdr_t)) return;
    const ip_hdr_t *ip = (const ip_hdr_t *)pkt;
    if ((ip->vihl >> 4) != 4) return;
    size_t ihl = (size_t)(ip->vihl & 0x0F) * 4;
    if (ihl < sizeof(ip_hdr_t) || ihl > len) return;
    uint16_t total = be16(ip->total);
    if (total < ihl || total > len) return;
    if (csum_fold(csum_partial(0, pkt, ihl)) != 0) { ni.rx_dropped++; return; }
    if (be16(ip->frag) & 0x3FFFu) return;              /* fragmented: dropped */
    if (!dst_is_us(ip->dst)) return;
    arp_learn(ip->src, src_mac);

    const uint8_t *payload = pkt + ihl;
    size_t plen = total - ihl;
    uint16_t sport = 0, dport = 0;
    if ((ip->proto == NET_PROTO_UDP || ip->proto == NET_PROTO_TCP) && plen >= 4) {
        sport = (uint16_t)((payload[0] << 8) | payload[1]);
        dport = (uint16_t)((payload[2] << 8) | payload[3]);
    }
    if (!fw_check4(FW_DIR_IN, ip->proto, ip->src, ip->dst, sport, dport)) {
        ni.rx_dropped++;
        return;
    }
    switch (ip->proto) {
    case NET_PROTO_ICMP: icmp_input(ip->src, payload, plen); break;
    case NET_PROTO_UDP:  net_udp_input(ip->src, payload, plen); break;
    case NET_PROTO_TCP:  net_tcp_input(ip->src, payload, plen); break;
    default: break;
    }
}

static void eth_input(const uint8_t *frame, size_t len) {
    if (len < sizeof(eth_hdr_t)) return;
    const eth_hdr_t *eth = (const eth_hdr_t *)frame;
    if (memcmp(eth->dst, ni.mac, 6) && !(eth->dst[0] & 1) &&
        !(eth->dst[0] == 0xFF && eth->dst[1] == 0xFF))
        return;
    uint16_t type = be16(eth->type);
    if (type == ETH_ARP) arp_input(frame + sizeof *eth, len - sizeof *eth);
    else if (type == ETH_IP) ip_input(eth->src, frame + sizeof *eth, len - sizeof *eth);
    else if (type == ETH_IP6) net6_input(eth->src, frame + sizeof *eth, len - sizeof *eth);
}

/* ---------------------------------------------------------------- NIC polling */

static void e1000_poll(void) {
    if (!ni.present || !nic_mmio || in_rx) return;
    in_rx = true;
    for (;;) {
        e1000_rx_desc_t *d = &rx_desc[rx_tail];
        if (!(d->status & 1u)) break;
        uint16_t len = d->length;
        if ((d->status & 2u) && !d->errors && len >= 14 && len <= NET_FRAME_MAX) {
            ni.rx_packets++;
            ni.rx_bytes += len;
            eth_input(rx_buf[rx_tail], len);
        } else {
            ni.rx_dropped++;
        }
        d->status = 0;
        nic_write(E1000_RDT, rx_tail);
        rx_tail = (rx_tail + 1) % RX_DESC;
    }
    in_rx = false;
}

bool net_connecting;   /* a blocking connect must not service inbound HTTP */

void net_poll(void) {
    if (!ni.present) return;
    if (nic_kind == NIC_RTL8139) rtl_poll();
    else e1000_poll();
    lo_poll();
    if (in_poll) return;            /* already inside the outer poll */
    in_poll = true;
    net_sock_poll();
    if (!net_connecting) net_http_poll();
    uint64_t now = arch_ticks_ms();
    if (now - last_link_ms >= 1000) {
        last_link_ms = now;
        if (nic_kind == NIC_RTL8139) ni.link_up = rtl_link_up();
        else ni.link_up = (nic_read(E1000_STATUS) & 2u) != 0;
    }
    net6_poll();
    in_poll = false;
}

/* ---------------------------------------------------------------- lifecycle */

static void net_clear_state(void) {
    memset(&ni, 0, sizeof ni);
    nic_kind = NIC_NONE;
    nic_io = 0;
    memcpy(ni.model, "none", 4);
    strncpy(ni.dhcp_state, "offline", sizeof ni.dhcp_state - 1);
    arp_clear();
    ip_id = 1;
    ping_got = false;
}

bool net_init(void) {
    net_sock_shutdown();
    net_clear_state();
    net6_init();
    nic_mmio = NULL;
    nic_kind = NIC_NONE;
    nic_io = 0;
    last_link_ms = arch_ticks_ms();

    if (!nic_probe()) {
        kprintf("[ .. ] no network adapter (e1000 or rtl8139)\n");
        return false;
    }
    if (nic_kind == NIC_RTL8139) {
        if (!rtl_init()) {
            kprintf("[warn] rtl8139 initialisation failed\n");
            nic_io = 0;
            nic_kind = NIC_NONE;
            return false;
        }
        ni.present = true;
        strncpy(ni.model, "rtl8139", sizeof ni.model - 1);
    } else {
        if (!e1000_init()) {
            kprintf("[warn] e1000 initialisation failed\n");
            nic_mmio = NULL;
            nic_kind = NIC_NONE;
            return false;
        }
        ni.present = true;
        strncpy(ni.model, "e1000", sizeof ni.model - 1);
    }
    net6_init();
    ni.dhcp = true;
    strncpy(ni.dhcp_state, "discovering", sizeof ni.dhcp_state - 1);
    net_dhcp_start();
    return true;
}

bool net_dhcp(void) {
    if (!ni.present) return false;
    bool ok = net_dhcp_renew(8000);
    ni.dhcp = ok;
    return ok;
}

bool net_set_static(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4]) {
    if (!ni.present) return false;
    if (ip_is_zero(ip)) return false;
    net_dhcp_stop();
    memcpy(ni.ip, ip, 4);
    memcpy(ni.mask, mask, 4);
    memcpy(ni.gw, gw, 4);
    ni.dhcp = false;
    ni.lease_s = 0;
    strncpy(ni.dhcp_state, "static", sizeof ni.dhcp_state - 1);
    arp_clear();
    return true;
}

void net_set_dns(const uint8_t dns[4]) {
    memcpy(ni.dns, dns, 4);
}

void net_set_firewall(bool block_inbound, bool block_icmp) {
    fw_set_default(FW_DIR_IN, !block_inbound);
    fw_set_icmp_block(block_icmp);
}

void net_set_firewall_out(bool block_outbound) {
    fw_set_default(FW_DIR_OUT, !block_outbound);
}

/* --------------------------------------------------------------------- ping */

int net_ping(const uint8_t ip[4], int count, uint32_t *rtt_ms, stream_t *out) {
    uint8_t target[4], display[4];
    memcpy(display, ip, 4);
    memcpy(target, ip, 4);
    if (target[0] == 127) memcpy(target, ni.ip, 4);   /* loopback */
    ip = target;
    if (!ni.present) {
        if (out) stream_printf(out, "ping: no network adapter\n");
        return -1;
    }
    if (ip_is_zero(ni.ip)) {
        if (out) stream_printf(out, "ping: no local address yet (dhcp pending)\n");
        return -1;
    }
    if (count <= 0) count = 3;
    if (count > 10) count = 10;
    ping_id = (uint16_t)(net_random() & 0xFFFFu);
    int replies = 0, n = 0;
    uint32_t total_rtt = 0;
    for (int i = 0; i < count; i++) {
        uint8_t pkt[8 + 32];
        icmp_hdr_t *icmp = (icmp_hdr_t *)pkt;
        memset(pkt, 0, sizeof pkt);
        icmp->type = 8;
        icmp->id = be16(ping_id);
        icmp->seq = be16((uint16_t)i);
        for (size_t k = sizeof *icmp; k < sizeof pkt; k++) pkt[k] = (uint8_t)('a' + (k % 23));
        icmp->csum = be16(csum_fold(csum_partial(0, pkt, sizeof pkt)));

        ping_got = false;
        ping_wait_seq = (uint16_t)i;
        ping_sent_ms = arch_ticks_ms();
        ping_rtt_ms = 0;
        if (!net_ip_send(NET_PROTO_ICMP, ip, pkt, sizeof pkt)) {
            if (out) stream_printf(out, "ping: cannot reach the next hop\n");
            break;
        }
        uint64_t end = arch_ticks_ms() + 1200;
        while (arch_ticks_ms() < end && !ping_got) {
            net_poll();
            cpu_hlt();
        }
        n++;
        if (ping_got) {
            replies++;
            total_rtt += ping_rtt_ms;
            if (out) {
                char s[32];
                net_format_ip(s, sizeof s, display);
                stream_printf(out, "64 bytes from %s: icmp_seq=%d time=%lums\n",
                              s, i, (unsigned long)ping_rtt_ms);
            }
        } else if (out) {
            stream_printf(out, "request timeout for icmp_seq=%d\n", i);
        }
        if (i + 1 < count) net_sleep(120);
    }
    net_poll();
    if (rtt_ms) *rtt_ms = replies ? total_rtt / (uint32_t)replies : 0;
    if (out && n) {
        stream_printf(out, "%d packets transmitted, %d received, %d%% loss\n",
                      n, replies, ((n - replies) * 100) / n);
    }
    return replies;
}

/* ------------------------------------------------------------------- status */

static void mac_text(char *buf, size_t cap) {
    ksnprintf(buf, cap, "%02x:%02x:%02x:%02x:%02x:%02x",
              ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5]);
}

void net_status(stream_t *out) {
    if (!ni.present) {
        stream_printf(out, "network: no supported adapter (Intel 82540EM or RTL8139)\n");
        return;
    }
    char mac[24], ip[20], mask[20], gw[20], dns[20];
    mac_text(mac, sizeof mac);
    net_format_ip(ip, sizeof ip, ni.ip);
    net_format_ip(mask, sizeof mask, ni.mask);
    net_format_ip(gw, sizeof gw, ni.gw);
    net_format_ip(dns, sizeof dns, ni.dns);
    stream_printf(out, "network: %s %s, link %s, irq %u\n", ni.model, mac,
                  ni.link_up ? "up" : "down", ni.irq);
    if (ip_is_zero(ni.ip))
        stream_printf(out, "  address  none (%s)\n", ni.dhcp_state);
    else
        stream_printf(out, "  address  %s/%s %s, lease %lu s\n", ip, mask,
                      ni.dhcp_state, (unsigned long)ni.lease_s);
    stream_printf(out, "  gateway  %s   dns %s\n", gw, dns);
    stream_printf(out, "  traffic  rx %lu pkts / %lu KiB, tx %lu pkts / %lu KiB, %lu dropped\n",
                  (unsigned long)ni.rx_packets, (unsigned long)(ni.rx_bytes / 1024),
                  (unsigned long)ni.tx_packets, (unsigned long)(ni.tx_bytes / 1024),
                  (unsigned long)ni.rx_dropped);
    stream_printf(out, "  firewall inbound %s, icmp %s, %d rules, %llu dropped\n",
                  fw_default(FW_DIR_IN) ? "open" : "blocked",
                  fw_icmp_blocked() ? "blocked" : "allowed",
                  fw_rule_count(), (unsigned long long)fw_dropped());
    net_sock_row_t rows[NET_MAX_SOCKETS];
    int n = net_sockets_snapshot(rows, NET_MAX_SOCKETS);
    stream_printf(out, "  sockets  %d open\n", n);
    for (int i = 0; i < n; i++) {
        const char *proto = rows[i].type == NET_TCP ? "tcp" : "udp";
        const char *state = "";
        if (rows[i].type == NET_TCP) {
            static const char *names[] = { "closed", "syn-sent", "syn-recv",
                                           "established", "fin-wait", "close-wait",
                                           "last-ack", "listen" };
            state = names[rows[i].state < 8 ? rows[i].state : 0];
        }
        char peer[20];
        net_format_ip(peer, sizeof peer, rows[i].peer);
        if (rows[i].type == NET_TCP && rows[i].state == TCP_LISTEN)
            stream_printf(out, "    %s  port %u  %s\n", proto, rows[i].lport, state);
        else if (ip_is_zero(rows[i].peer))
            stream_printf(out, "    %s  port %u  %s\n", proto, rows[i].lport, state);
        else
            stream_printf(out, "    %s  %u -> %s:%u  %s\n", proto, rows[i].lport,
                          peer, rows[i].rport, state);
    }
    uint16_t port;
    if (http_server_running(&port))
        stream_printf(out, "  http     serving %s on port %u (%lu requests)\n",
                      http_server_root(), port, (unsigned long)http_server_hits());
    else
        stream_printf(out, "  http     server off\n");
}

/* ----------------------------------------------------------------- selftest */

static int net_core_selftest(stream_t *out) {
    int fails = 0;
    /* RFC-style header: checksum must be 0xb1e6. */
    static const uint8_t hdr[20] = {
        0x45, 0x00, 0x00, 0x3C, 0x1C, 0x46, 0x40, 0x00, 0x40, 0x06,
        0x00, 0x00, 0xAC, 0x10, 0x0A, 0x63, 0xAC, 0x10, 0x0A, 0x0C,
    };
    uint16_t c = csum_fold(csum_partial(0, hdr, sizeof hdr));
    if (c != 0xB1E6) {
        stream_printf(out, "  network: ip checksum %04x, expected b1e6\n", c);
        fails++;
    }
    uint8_t ip[4];
    if (!net_parse_ip("192.168.1.20", ip) || ip[0] != 192 || ip[3] != 20) {
        stream_printf(out, "  network: ipv4 parser\n");
        fails++;
    }
    if (net_parse_ip("1.2.3", ip) || net_parse_ip("1.2.3.256", ip) ||
        net_parse_ip("1.2.3.4.5", ip)) {
        stream_printf(out, "  network: ipv4 parser accepted an invalid address\n");
        fails++;
    }
    char text[20];
    net_format_ip(text, sizeof text, (const uint8_t[]){ 10, 0, 2, 15 });
    if (strcmp(text, "10.0.2.15")) {
        stream_printf(out, "  network: ipv4 formatter\n");
        fails++;
    }
    return fails;
}

int net_selftest(stream_t *out) {
    int fails = net_core_selftest(out);
    fails += net_sock_selftest(out);
    fails += net_http_selftest(out);
    return fails;
}
