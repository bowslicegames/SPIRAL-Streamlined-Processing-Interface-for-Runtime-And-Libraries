/* Spiral - xHCI host controller and USB HID boot devices
 *
 * This is the driver real machines need: from the first xHCI-era chipsets,
 * keyboards and mice are USB devices and there is no 8042 in the path.  The
 * driver uses the xHCI 1.0 interfaces that every controller implements:
 *
 *   capability   CAPLENGTH, HCIVERSION, HCSPARAMS1/2, HCCPARAMS1, DBOFF, RTSOFF
 *   operational  USBCMD, USBSTS, CRCR, DCBAAP, CONFIG and the port registers
 *   runtime      interrupter 0: ERSTSZ, ERSTBA, ERDP
 *   doorbell     command ring (0) and one per device slot
 *
 * It builds the command ring, the event ring (through one ERST segment),
 * the device context base array and a transfer ring per endpoint.  All DMA
 * memory comes from the frame allocator, which is identity mapped in the
 * kernel window, so the pointers are also the physical addresses the
 * controller reads.
 *
 * Enumeration is the standard xHCI sequence: port reset, Enable Slot,
 * Address Device with an input context that carries EP0, GET_DESCRIPTOR for
 * the device and configuration, SET_CONFIGURATION, the HID SET_PROTOCOL and
 * SET_IDLE class requests, then Configure Endpoint for the interrupt IN
 * endpoint.  Reports are read with one normal TRB at a time and re-armed
 * after every completion, so no interrupt route (MSI or IOAPIC) is needed.
 *
 * Hubs are not supported yet: a device behind a hub is left alone and the
 * port is reported, instead of being misaddressed as a root-port device.
 */
#include "xhci.h"
#include "pci.h"
#include "paging.h"
#include "platform.h"

#define TRBS            256     /* TRBs in one ring segment (4 KiB page) */
#define XHCI_MAX_SLOTS  16
#define XHCI_MAX_PORTS  16
#define PORT_BASE       0x400

/* TRB types (xHCI 1.0 table 6-91 / 6-92) */
#define TRB_NORMAL      1
#define TRB_SETUP       2
#define TRB_DATA        3
#define TRB_STATUS      4
#define TRB_LINK        6
#define TRB_ENABLE_SLOT 9
#define TRB_DISABLE_SLOT 10
#define TRB_ADDRESS     11
#define TRB_CONFIGURE   12
#define TRB_EVT_XFER    32
#define TRB_EVT_CMD     33

/* TRB control bits */
#define TRB_C           (1u << 0)
#define TRB_TC          (1u << 1)
#define TRB_IOC         (1u << 5)
#define TRB_IDT         (1u << 6)
#define TRB_DIR_IN      (1u << 16)

/* Endpoint context */
#define EP_TYPE_CONTROL  4u
#define EP_TYPE_INT_IN   7u

#define COMP_SUCCESS     1u
#define COMP_SHORT       13u

typedef struct {
    uint8_t *base;
    uint64_t addr;      /* physical address of the segment */
    uint32_t idx;
    bool     pcs;       /* producer cycle state */
} ring_t;

typedef struct {
    bool     used;
    uint8_t  slot;
    bool     is_mouse, ready;
    uint8_t  dci;        /* device slot endpoint id of the interrupt IN ep */
    uint16_t mps;         /* EP0 max packet size */
    uint16_t ep_mps;      /* interrupt endpoint max packet size */
    uint8_t *ictx, *dctx;
    ring_t   ep0, ep;
    uint8_t *buf;         /* one page for control data and HID reports */
    uint8_t  last_keys[6];
    uint32_t xfer_req;          /* bytes requested by the queued report */
    bool     in_flight;
    uint8_t  repeat_key, repeat_mods;
    uint64_t repeat_at;
    bool     repeat_on;
} usb_dev_t;

static struct {
    bool      present, running;
    volatile uint8_t *mmio;
    uint64_t  mmio_size;
    uint32_t  caplen, version, dboff, rtsoff;
    uint32_t  max_slots, max_ports;
    uint32_t  ctl_residual;
    uint32_t  ctx;                 /* context entry size: 32 or 64 bytes */
    uint8_t  *dcbaa;
    uint8_t  *scratch_array;
    void     *scratch_pages[128];
    uint32_t  scratch_count;
    ring_t    cmd;
    uint8_t  *evt;
    uint8_t  *erst;
    uint64_t  evt_addr;
    uint32_t  evt_idx, evt_size;
    bool      evt_pcs;
    uint32_t  wait_cmd;
    bool      wait_done;
    uint32_t  wait_slot, wait_cc;
    uint32_t  ctl_slot;
    bool      ctl_done;
    uint32_t  ctl_cc;
    usb_dev_t dev[XHCI_MAX_DEVICES];
    int       ndev;
    xhci_info_t info;
} xh;

static inline uint32_t rd32(const volatile void *p) {
    return *(volatile const uint32_t *)p;
}

static inline void wr32(volatile void *p, uint32_t v) {
    *(volatile uint32_t *)p = v;
}

static inline uint64_t phys(const void *p) {
    return (uint64_t)(uintptr_t)p;
}

static inline uint64_t div_round(uint64_t a, uint64_t b) {
    return b ? a / b : 0;
}

/* TSC-based deadline works while interrupts are still off (input_init runs
 * before the timer is unmasked), so a missing controller cannot hang boot. */
static bool expired(uint64_t start, uint64_t ms) {
    const platform_info_t *p = platform_info();
    if (!p->tsc_hz) return false;
    return cpu_rdtsc() - start > div_round(p->tsc_hz, 1000) * ms;
}

static volatile uint8_t *opr(void) { return xh.mmio + xh.caplen; }
static volatile uint8_t *rt(void)  { return xh.mmio + xh.rtsoff; }
static volatile uint8_t *db(void)  { return xh.mmio + xh.dboff; }

/* ------------------------------------------------------------------- rings */

static void ring_init(ring_t *r, void *page) {
    r->base = page;
    r->addr = phys(page);
    r->idx = 0;
    r->pcs = true;
}

/* Write one TRB, wrapping through a Link TRB at the end of the segment.
 * Returns the physical address of the TRB that was written (the command
 * completion event carries that address). */
static uint64_t ring_push(ring_t *r, uint64_t param, uint32_t status,
                          uint32_t control) {
    if (r->idx >= TRBS - 1) {
        volatile uint8_t *t = r->base + (TRBS - 1) * 16;
        wr32(t + 0, (uint32_t)r->addr);
        wr32(t + 4, (uint32_t)(r->addr >> 32));
        wr32(t + 8, 0);
        wr32(t + 12, (TRB_LINK << 10) | TRB_TC | (r->pcs ? TRB_C : 0));
        r->idx = 0;
        r->pcs = !r->pcs;
        __sync_synchronize();
    }
    uint64_t addr = r->addr + (uint64_t)r->idx * 16;
    volatile uint8_t *t = r->base + r->idx * 16;
    wr32(t + 0, (uint32_t)param);
    wr32(t + 4, (uint32_t)(param >> 32));
    wr32(t + 8, status);
    wr32(t + 12, control | (r->pcs ? TRB_C : 0));
    __sync_synchronize();
    r->idx++;
    return addr;
}

/* -------------------------------------------------------- event ring drain */

static usb_dev_t *dev_by_slot(uint32_t slot) {
    /* A device is in the table (d->used) before the enumeration that owns
     * it finishes; xh.ndev counts only configured HID devices, so searching
     * up to it would miss the transfer event for a control request. */
    for (int i = 0; i < XHCI_MAX_DEVICES; i++)
        if (xh.dev[i].used && xh.dev[i].slot == slot) return &xh.dev[i];
    return NULL;
}

static void hid_keyboard_report(usb_dev_t *d, const uint8_t *r);
static void hid_mouse_report(usb_dev_t *d, const uint8_t *r);
static void queue_hid(usb_dev_t *d);

static void xfer_event(uint32_t slot, uint32_t ep, uint32_t cc,
                       uint32_t len, uint64_t ptr) {
    usb_dev_t *d = dev_by_slot(slot);
    if (!d) return;
    if (ep == 1) {
        if (slot == xh.ctl_slot) {
            xh.ctl_done = true;
            xh.ctl_cc = cc;
            xh.ctl_residual = len;
        }
        return;
    }
    if (ep != d->dci) return;
    d->in_flight = false;
    if (cc == COMP_SUCCESS || cc == COMP_SHORT) {
        /* A short interrupt packet is not a complete boot report.  Parsing
         * stale bytes from the buffer would create phantom input. */
        uint32_t need = d->is_mouse ? 3u : 8u;
        /* Transfer Event Length is the residual, not bytes transferred. */
        uint32_t actual = d->xfer_req > len ? d->xfer_req - len : 0;
        if (actual >= need) {
            if (d->is_mouse) hid_mouse_report(d, d->buf);
            else hid_keyboard_report(d, d->buf);
        }
        queue_hid(d);
    }
}

static void events_drain(void) {
    if (!xh.evt) return;
    for (int n = 0; n < TRBS; n++) {
        volatile uint8_t *t = xh.evt + xh.evt_idx * 16;
        uint32_t control = rd32(t + 12);
        if ((control & TRB_C) != (xh.evt_pcs ? TRB_C : 0)) break;
        uint64_t param = (uint64_t)rd32(t + 0) |
                         ((uint64_t)rd32(t + 4) << 32);
        uint32_t status = rd32(t + 8);
        uint32_t type = (control >> 10) & 0x3F;
        uint32_t slot = (control >> 24) & 0xFF;
        uint32_t ep = (control >> 16) & 0x1F;
        uint32_t cc = (status >> 24) & 0xFF;
        if (type == TRB_EVT_CMD) {
            xh.wait_done = true;
            xh.wait_cmd = (uint32_t)param;
            xh.wait_slot = slot;
            xh.wait_cc = cc;
        } else if (type == TRB_EVT_XFER) {
            xfer_event(slot, ep, cc, status & 0xFFFFFFu, param);
        }
        xh.evt_idx++;
        if (xh.evt_idx >= xh.evt_size) {
            xh.evt_idx = 0;
            xh.evt_pcs = !xh.evt_pcs;
        }
    }
    uint64_t erdp = xh.evt_addr + (uint64_t)xh.evt_idx * 16;
    wr32(rt() + 0x20 + 0x18, (uint32_t)erdp | (1u << 3));
    wr32(rt() + 0x20 + 0x1c, (uint32_t)(erdp >> 32));
}

/* ---------------------------------------------------------------- commands */

static bool command(uint32_t type, uint64_t param, uint32_t flags,
                    uint32_t *slot, uint32_t *cc) {
    xh.wait_done = false;
    xh.wait_cmd = 0;
    uint64_t addr = ring_push(&xh.cmd, param, 0, (type << 10) | flags);
    wr32(db(), 0);
    uint64_t start = cpu_rdtsc();
    for (uint32_t spin = 0; spin < 8000000; spin++) {
        events_drain();
        if (xh.wait_done) {
            if (xh.wait_cmd == (uint32_t)addr) {
                if (slot) *slot = xh.wait_slot;
                if (cc) *cc = xh.wait_cc;
                return true;
            }
        }
        cpu_relax();
        if ((spin & 0x7FF) == 0 && expired(start, 300)) break;
    }
    return false;
}

/* -------------------------------------------------------- control transfers */

static bool control(usb_dev_t *d, uint8_t type, uint8_t request,
                    uint16_t value, uint16_t index, void *data, uint16_t len) {
    uint8_t setup[8];
    setup[0] = type;
    setup[1] = request;
    setup[2] = (uint8_t)(value & 0xFF);
    setup[3] = (uint8_t)(value >> 8);
    setup[4] = (uint8_t)(index & 0xFF);
    setup[5] = (uint8_t)(index >> 8);
    setup[6] = (uint8_t)(len & 0xFF);
    setup[7] = (uint8_t)(len >> 8);

    uint64_t param = 0;
    for (int i = 0; i < 8; i++) param |= (uint64_t)setup[i] << (8 * i);
    bool in = (type & 0x80) != 0;

    xh.ctl_slot = d->slot;
    xh.ctl_done = false;
    xh.ctl_cc = 0;
    ring_push(&d->ep0, param, 8,
              (TRB_SETUP << 10) | TRB_IDT | (in ? TRB_DIR_IN : 0));
    if (len)
        ring_push(&d->ep0, phys(data), len,
                  (TRB_DATA << 10) | (in ? TRB_DIR_IN : 0));
    ring_push(&d->ep0, 0, 0,
              (TRB_STATUS << 10) | (in ? 0 : TRB_DIR_IN) | TRB_IOC);
    wr32(db() + 4 * d->slot, 1);      /* doorbell: DCI 1 (EP0) */

    uint64_t start = cpu_rdtsc();
    for (uint32_t spin = 0; spin < 8000000; spin++) {
        events_drain();
        if (xh.ctl_done) {
            if (xh.ctl_cc != COMP_SUCCESS && xh.ctl_cc != COMP_SHORT)
                return false;
            /* Never parse a descriptor or class reply that arrived short:
             * a nonzero residual means the rest of the buffer is stale. */
            return !in || !len || xh.ctl_residual == 0;
        }
        cpu_relax();
        if ((spin & 0x7FF) == 0 && expired(start, 300)) break;
    }
    return false;
}

/* -------------------------------------------------------------- HID reports */

int xhci_hid_translate(uint8_t usage, bool shift, bool ctrl, bool num,
                        char *ch) {
    static const char shifted_digit[10] = {
        ')', '!', '@', '#', '$', '%', '^', '&', '*', '('
    };
    if (ch) *ch = 0;

    if (usage >= 0x04 && usage <= 0x1D) {           /* a .. z */
        char c = (char)('a' + (usage - 0x04));
        if (ctrl) {
            switch (c) {
            case 'a': return IN_CTRL_A;
            case 'c': return IN_CTRL_C;
            case 'd': return IN_CTRL_D;
            case 'e': return IN_CTRL_E;
            case 'f': return IN_CTRL_F;
            case 'k': return IN_CTRL_K;
            case 'l': return IN_CTRL_L;
            case 'r': return IN_CTRL_R;
            case 's': return IN_CTRL_S;
            case 't': return IN_CTRL_T;
            case 'u': return IN_CTRL_U;
            case 'w': return IN_CTRL_W;
            default: break;
            }
        }
        if (ch) *ch = shift ? (char)toupper(c) : c;
        return IN_CHAR;
    }
    if (usage >= 0x1E && usage <= 0x27) {           /* 1 .. 9, 0 */
        int n = (usage - 0x1E + 1) % 10;
        if (ch) *ch = shift ? shifted_digit[n] : (char)(n ? '0' + n : '0');
        return IN_CHAR;
    }

    switch (usage) {
    case 0x28: return IN_ENTER;
    case 0x29: return IN_ESC;
    case 0x2A: return IN_BACKSPACE;
    case 0x2B: return IN_TAB;
    case 0x2C: if (ch) *ch = ' '; return IN_CHAR;
    case 0x2D: if (ch) *ch = shift ? '_' : '-'; return IN_CHAR;
    case 0x2E: if (ch) *ch = shift ? '+' : '='; return IN_CHAR;
    case 0x2F: if (ch) *ch = shift ? '{' : '['; return IN_CHAR;
    case 0x30: if (ch) *ch = shift ? '}' : ']'; return IN_CHAR;
    case 0x31: if (ch) *ch = shift ? '|' : '\\'; return IN_CHAR;
    case 0x32: if (ch) *ch = shift ? ':' : ';'; return IN_CHAR;
    case 0x33: if (ch) *ch = shift ? '"' : '\''; return IN_CHAR;
    case 0x34: if (ch) *ch = shift ? '~' : '`'; return IN_CHAR;
    case 0x35: if (ch) *ch = shift ? '<' : ','; return IN_CHAR;
    case 0x36: if (ch) *ch = shift ? '>' : '.'; return IN_CHAR;
    case 0x37: if (ch) *ch = shift ? '?' : '/'; return IN_CHAR;
    case 0x53: return IN_NONE;                 /* Num Lock: toggled above */
    case 0x54: if (ch) *ch = '/'; return IN_CHAR;
    case 0x55: if (ch) *ch = '*'; return IN_CHAR;
    case 0x56: if (ch) *ch = '-'; return IN_CHAR;
    case 0x57: if (ch) *ch = '+'; return IN_CHAR;
    case 0x58: return IN_ENTER;
    case 0x59: case 0x5A: case 0x5B: case 0x5C:
    case 0x5D: case 0x5E: case 0x5F: case 0x60: case 0x61:
        if (num) {
            if (ch) *ch = (char)('1' + (usage - 0x59));
            return IN_CHAR;
        }
        switch (usage) {                       /* navigation when Num Lock is off */
        case 0x59: return IN_END;
        case 0x5A: return IN_DOWN;
        case 0x5B: return IN_DOWN;             /* page down has no event */
        case 0x5C: return IN_LEFT;
        case 0x5D: return IN_NONE;
        case 0x5E: return IN_RIGHT;
        case 0x5F: return IN_HOME;
        case 0x60: return IN_UP;
        case 0x61: return IN_UP;               /* page up has no event */
        default: return IN_NONE;
        }
    case 0x62:
        if (num) { if (ch) *ch = '0'; return IN_CHAR; }
        return IN_NONE;                        /* Insert has no event */
    case 0x63:
        if (num) { if (ch) *ch = '.'; return IN_CHAR; }
        return IN_DELETE;
    case 0x67: if (ch) *ch = '='; return IN_CHAR;
    case 0x4A: return IN_HOME;
    case 0x4C: return IN_DELETE;
    case 0x4D: return IN_END;
    case 0x4F: return IN_RIGHT;
    case 0x50: return IN_LEFT;
    case 0x51: return IN_DOWN;
    case 0x52: return IN_UP;
    case 0x3A: return IN_F1;
    case 0x3B: return IN_F2;
    case 0x3C: return IN_F3;
    case 0x3D: return IN_F4;
    case 0x3E: return IN_F5;
    case 0x3F: return IN_F6;
    case 0x40: return IN_F7;
    case 0x41: return IN_F8;
    case 0x42: return IN_F9;
    case 0x45: return IN_F12;
    default: return -1;
    }
}

static void hid_emit(uint8_t usage, uint8_t mods) {
    bool shift = (mods & 0x22) != 0;     /* left or right shift */
    bool ctrl = (mods & 0x11) != 0;      /* left or right control */
    char ch = 0;
    int ev = xhci_hid_translate(usage, shift, ctrl, input_num_lock(), &ch);
    if (ev == IN_CHAR) {
        bool caps = input_caps_lock();
        if (caps && !shift && ch >= 'a' && ch <= 'z')
            ch = (char)(ch - 'a' + 'A');
        else if (caps && shift && ch >= 'A' && ch <= 'Z')
            ch = (char)(ch - 'A' + 'a');
        input_push_event(IN_CHAR, ch);
    } else if (ev > 0) {
        input_push_event(ev, 0);
    }
}

static void hid_keyboard_report(usb_dev_t *d, const uint8_t *r) {
    uint8_t mods = r[0];

    for (int i = 0; i < 6; i++) {
        uint8_t u = r[2 + i];
        if (!u) continue;
        bool known = false;
        for (int k = 0; k < 6; k++)
            if (d->last_keys[k] == u) known = true;
        if (known) continue;
        if (u == 0x39) {                 /* Caps Lock */
            input_toggle_caps();
            continue;
        }
        if (u == 0x53) {                 /* Num Lock */
            input_toggle_num();
            continue;
        }
        hid_emit(u, mods);
    }

    /* The boot protocol reports changes only: remember the first held key
     * so the tick can repeat it like the 8042 path does. */
    uint8_t first = 0;
    for (int i = 0; i < 6; i++)
        if (r[2 + i]) { first = r[2 + i]; break; }
    if (first != d->repeat_key || !first) {
        d->repeat_key = first;
        d->repeat_mods = mods;
        d->repeat_on = first != 0 && first != 0x39 && first != 0x53;
        d->repeat_at = arch_ticks_ms() + 500;
    } else {
        d->repeat_mods = mods;
    }
    memcpy(d->last_keys, r + 2, 6);
}

static void hid_mouse_report(usb_dev_t *d, const uint8_t *r) {
    (void)d;
    int dx = (int)(int8_t)r[1];
    int dy = (int)(int8_t)r[2];
    input_pointer_report(dx, dy, (uint8_t)(r[0] & 0x07));
}

static void queue_hid(usb_dev_t *d) {
    if (!d->ready || d->in_flight) return;
    uint32_t len = d->is_mouse ? 3 : 8;
    d->xfer_req = len;
    ring_push(&d->ep, phys(d->buf), len, (TRB_NORMAL << 10) | TRB_IOC);
    d->in_flight = true;
    wr32(db() + 4 * d->slot, d->dci);
}

/* ------------------------------------------------------------ port handling */

static volatile uint8_t *port_reg(uint32_t port) {
    return opr() + PORT_BASE + (uint64_t)(port - 1) * 0x10;
}

static bool port_reset(uint32_t port, uint32_t *speed) {
    volatile uint8_t *p = port_reg(port);
    uint32_t sc = rd32(p);
    if (!(sc & 1)) return false;                       /* CCS */
    *speed = (sc >> 10) & 0xF;

    /* Firmware may leave a port unpowered: request power and wait for PP
     * before resetting, instead of writing PR to a port that is off. */
    if (!(sc & (1u << 9))) {
        wr32(p, sc | (1u << 9));
        uint64_t start = cpu_rdtsc();
        while (!(rd32(p) & (1u << 9)) && !expired(start, 100)) cpu_relax();
        sc = rd32(p);
        if (!(sc & (1u << 9))) return false;   /* port will not power */
        *speed = (sc >> 10) & 0xF;               /* speed may appear now */
    }
    /* A USB3 port has to be in U0 before reset; a firmware-left RxDetect
     * or polling link state is moved to U0 first. */
    if (*speed >= 4 && ((sc >> 5) & 0xF) != 0) {
        /* PLS is only writable together with the Link State Write Strobe. */
        wr32(p, (sc & ~(0xFu << 5)) | (1u << 16));
        uint64_t start = cpu_rdtsc();
        while (((rd32(p) >> 5) & 0xF) != 0 && !expired(start, 100)) cpu_relax();
        sc = rd32(p);
    }
    wr32(p, sc | (1u << 17) | (1u << 21));             /* clear CSC/PRC */
    wr32(p, (rd32(p) & ~0x1F0u) | (1u << 4));           /* PR */
    uint64_t start = cpu_rdtsc();
    for (uint32_t spin = 0; spin < 4000000; spin++) {
        sc = rd32(p);
        if (!(sc & (1u << 4)) && (sc & (1u << 1))) break;
        cpu_relax();
        if ((spin & 0x3FF) == 0 && expired(start, 200)) break;
    }
    sc = rd32(p);
    wr32(p, sc | (1u << 21));                            /* clear PRC */
    return (sc & 1) != 0 && (sc & (1u << 1)) != 0;
}

/* ---------------------------------------------------------------- device */

static void fill_input_slot(uint8_t *ictx, uint32_t slot_dci, uint32_t port,
                            uint32_t speed) {
    uint8_t *slotc = ictx + xh.ctx;
    uint32_t *s = (uint32_t *)slotc;
    s[0] = (speed << 20) | ((slot_dci & 0x1F) << 27);
    s[1] = port << 16;
    s[2] = 0;
    s[3] = 0;
}

static void fail_note(const char *text) {
    if (!xh.info.note[0])
        ksnprintf(xh.info.note, sizeof xh.info.note, "%s", text);
}

/* bMaxPacketSize0 is the exponent for USB2 sizes (8..64) and 9 for the
 * SuperSpeed 512-byte EP0; anything else is not a legal descriptor. */
static uint16_t ep0_mps(uint8_t e) {
    if (e >= 3 && e <= 6) return (uint16_t)(1u << e);  /* 8..64 */
    if (e == 9) return 512;                            /* SuperSpeed */
    return 0;
}

/* xHCI 6.2.3.6/Table 6-12: HS/SS interrupt interval is bInterval-1 (0..15);
 * FS/LS is floor(log2(bInterval * 8)), clamped to the legal 3..10 range. */
static uint32_t intr_interval(uint8_t binterval, uint8_t speed) {
    if (speed >= 3) {
        uint32_t v = binterval ? (uint32_t)binterval - 1 : 0;
        return v > 15 ? 15 : v;
    }
    uint32_t v = 0;
    for (uint32_t n = binterval; n > 1; n >>= 1) v++;
    v += 3;
    if (v < 3) v = 3;
    if (v > 10) v = 10;
    return v;
}

static void device_release(usb_dev_t *d) {
    if (!d) return;
    if (d->ictx) page_free(d->ictx);
    if (d->dctx) page_free(d->dctx);
    if (d->ep0.base) page_free(d->ep0.base);
    if (d->ep.base) page_free(d->ep.base);
    if (d->buf) page_free(d->buf);
    memset(d, 0, sizeof *d);
}

static void scratch_free(void) {
    for (uint32_t i = 0; i < xh.scratch_count; i++)
        if (xh.scratch_pages[i]) page_free(xh.scratch_pages[i]);
    xh.scratch_count = 0;
    if (xh.scratch_array) page_free(xh.scratch_array);
    xh.scratch_array = NULL;
}

/* Stop the slot's endpoints before freeing any DMA the controller may still
 * read.  This runs only on attach failures; the command completion is the
 * last chance to quiesce the slot. */
static void attach_abort(usb_dev_t *d, uint32_t slot, const char *why) {
    if (slot) {
        uint32_t cc = 0;
        (void)command(TRB_DISABLE_SLOT, 0, slot << 24, NULL, &cc);
    }
    fail_note(why);
    device_release(d);
}

static void rings_free(void) {
    scratch_free();
    if (xh.cmd.base) page_free(xh.cmd.base);
    if (xh.evt) page_free(xh.evt);
    if (xh.erst) page_free(xh.erst);
    if (xh.dcbaa) page_free(xh.dcbaa);
    xh.cmd.base = NULL;
    xh.evt = NULL;
    xh.erst = NULL;
    xh.dcbaa = NULL;
}

static bool attach(uint32_t port, uint32_t speed) {
    if (xh.ndev >= XHCI_MAX_DEVICES) {
        fail_note("more devices than slots");
        return false;
    }
    uint32_t slot = 0, cc = 0;
    if (!command(TRB_ENABLE_SLOT, 0, 0, &slot, &cc) ||
        cc != COMP_SUCCESS || slot < 1 || slot > xh.max_slots) {
        fail_note("enable slot failed");
        return false;
    }

    usb_dev_t *d = &xh.dev[xh.ndev];
    memset(d, 0, sizeof *d);
    d->used = true;
    d->slot = (uint8_t)slot;
    /* USB3 EP0 starts at 512 bytes, HS at 64 and FS/LS at 8; the device
     * descriptor then decides the real value and may need a re-address. */
    d->mps = speed >= 4 ? 512 : speed == 3 ? 64 : 8;

    d->ictx = page_alloc();
    d->dctx = page_alloc();
    void *ep0_page = page_alloc();
    d->buf = page_alloc();
    if (!d->ictx || !d->dctx || !ep0_page || !d->buf) {
        attach_abort(d, slot, "no frames for xHCI");
        return false;
    }
    ring_init(&d->ep0, ep0_page);

    uint32_t *icc = (uint32_t *)d->ictx;
    icc[0] = 0;                                 /* drop: none */
    icc[1] = (1u << 0) | (1u << 1);             /* add: slot + EP0 */
    fill_input_slot(d->ictx, 1, port, speed);

    uint8_t *epc = d->ictx + 2 * xh.ctx;
    uint32_t *e = (uint32_t *)epc;
    e[0] = 0;
    e[1] = (EP_TYPE_CONTROL << 3) | (3u << 1) | (d->mps << 16);
    e[2] = (uint32_t)(d->ep0.addr | 1);           /* ring dequeue, DCS 1 */
    e[3] = (uint32_t)((d->ep0.addr | 1) >> 32);
    e[4] = 0;

    uint32_t *dcbaa = (uint32_t *)xh.dcbaa;
    dcbaa[2 * (slot - 1)] = (uint32_t)phys(d->dctx);
    dcbaa[2 * (slot - 1) + 1] = 0;

    if (!command(TRB_ADDRESS, phys(d->ictx), slot << 24, NULL, &cc) ||
        cc != COMP_SUCCESS) {
        attach_abort(d, slot, "address device failed");
        return false;
    }

    /* Device descriptor: only bMaxPacketSize0 is interesting, and EP0 was
     * set up with the speed's mandatory size (8 for FS/LS, 64 for HS/SS). */
    uint8_t *desc = d->buf;
    if (!control(d, 0x80, 0x06, 0x0100, 0, desc, 18)) {
        attach_abort(d, slot, "device descriptor read failed");
        return false;
    }
    uint16_t want_mps = ep0_mps(desc[7]);
    if (want_mps && want_mps != d->mps) {
        /* A device may advertise a different EP0 size than the speed's
         * default: re-address the slot with the size it asked for before
         * any other control transfer. */
        uint16_t old_mps = d->mps;
        d->mps = want_mps;
        uint32_t *c = (uint32_t *)(d->ictx + 2 * xh.ctx);
        c[1] = (c[1] & ~(0xFFFFu << 16)) | ((uint32_t)d->mps << 16);
        /* Re-address must keep the EP0 ring where it already is: the
         * controller reloads its dequeue from this context, so pointing it
         * at the segment base would replay or skip TRBs. */
        uint64_t dq = d->ep0.addr + (uint64_t)d->ep0.idx * 16;
        dq |= d->ep0.pcs ? 1u : 0u;
        c[2] = (uint32_t)dq;
        c[3] = (uint32_t)(dq >> 32);
        if (!command(TRB_ADDRESS, phys(d->ictx), slot << 24, NULL, &cc) ||
            cc != COMP_SUCCESS) {
            d->mps = old_mps;
            attach_abort(d, slot, "address device failed (EP0 size)");
            return false;
        }
    }

    uint8_t *hdr = d->buf;
    if (!control(d, 0x80, 0x06, 0x0200, 0, hdr, 9)) {
        attach_abort(d, slot, "config descriptor read failed");
        return false;
    }
    uint32_t total = (uint32_t)hdr[2] | ((uint32_t)hdr[3] << 8);
    if (total < 9 || total > 1024 || !control(d, 0x80, 0x06, 0x0200, 0,
                                              hdr, (uint16_t)total)) {
        attach_abort(d, slot, "config descriptor invalid");
        return false;
    }

    int proto = -1, iface = 0, dci = 0;
    uint16_t ep_mps = 0;
    uint8_t interval = 8;
    uint32_t off = 0;
    bool in_interface = false;
    while (off + 2 <= total) {
        uint8_t blen = hdr[off], dtype = hdr[off + 1];
        if (blen < 2 || off + blen > total) break;
        if (dtype == 4 && blen >= 9) {                 /* interface */
            in_interface = hdr[off + 5] == 3 && hdr[off + 6] == 1;
            if (in_interface) {
                proto = hdr[off + 7];
                iface = hdr[off + 2];
            }
        } else if (dtype == 5 && blen >= 7 && in_interface) {  /* endpoint */
            uint8_t addr = hdr[off + 2];
            if ((addr & 0x80) && (hdr[off + 3] & 3) == 3) {
                dci = (addr & 0x0F) * 2 + 1;
                ep_mps = (uint16_t)(hdr[off + 4] | (hdr[off + 5] << 8));
                interval = hdr[off + 6];
            }
        }
        off += blen;
    }
    if ((proto != 1 && proto != 2) || !dci || !ep_mps) {
        attach_abort(d, slot, "no HID boot interface");
        return false;
    }
    d->dci = (uint8_t)dci;
    d->ep_mps = ep_mps;
    d->is_mouse = proto == 2;

    if (!control(d, 0x00, 0x09, 1, 0, NULL, 0)) {       /* SET_CONFIGURATION */
        attach_abort(d, slot, "set configuration failed");
        return false;
    }
    if (!control(d, 0x21, 0x0B, 0, (uint16_t)iface, NULL, 0)) {  /* SET_PROTOCOL */
        attach_abort(d, slot, "set protocol failed");
        return false;
    }
    (void)control(d, 0x21, 0x0A, 0, (uint16_t)iface, NULL, 0);  /* SET_IDLE */

    uint8_t *cictx = page_alloc();
    void *ep_page = page_alloc();
    if (!cictx || !ep_page) {
        if (cictx) page_free(cictx);
        if (ep_page) page_free(ep_page);
        attach_abort(d, slot, "no frames for endpoint");
        return false;
    }
    ring_init(&d->ep, ep_page);
    uint32_t *cicc = (uint32_t *)cictx;
    cicc[0] = 0;
    cicc[1] = (1u << 0) | (1u << dci);      /* slot context + new endpoint */
    fill_input_slot(cictx, (uint32_t)dci, port, speed);
    uint8_t *ce = cictx + ((uint32_t)dci + 1) * xh.ctx;
    uint32_t *cee = (uint32_t *)ce;
    cee[0] = (intr_interval(interval, (uint8_t)speed) & 0xFFu) << 16;
    cee[1] = (EP_TYPE_INT_IN << 3) | (3u << 1) | ((uint32_t)ep_mps << 16);
    cee[2] = (uint32_t)(d->ep.addr | 1);
    cee[3] = (uint32_t)((d->ep.addr | 1) >> 32);
    /* Average TRB Length: one report per TRB.  Max ESIT Payload: the
     * endpoint's packet size, which is what a periodic scheduler needs. */
    cee[4] = 8 | ((uint32_t)ep_mps << 16);

    bool configured = command(TRB_CONFIGURE, phys(cictx),
                              (uint32_t)slot << 24, NULL, &cc) &&
                      cc == COMP_SUCCESS;
    /* The input context is read by the command, not by the running
     * endpoint; free it after completion or failure. */
    page_free(cictx);
    if (!configured) {
        attach_abort(d, slot, "configure endpoint failed");
        return false;
    }

    d->ready = true;
    xh.ndev++;
    if (d->is_mouse) xh.info.mice++;
    else xh.info.keyboards++;
    queue_hid(d);
    return true;
}

static void enumerate(void) {
    uint32_t ports = xh.max_ports;
    if (ports > XHCI_MAX_PORTS) ports = XHCI_MAX_PORTS;
    for (uint32_t port = 1; port <= ports; port++) {
        volatile uint8_t *p = port_reg(port);
        if (!(rd32(p) & 1)) continue;             /* CCS */
        uint32_t speed = 0;
        if (!port_reset(port, &speed)) continue;
        if (!speed) continue;       /* port did not report a speed id */
        xh.info.ports++;
        (void)attach(port, speed);
        if (xh.ndev >= XHCI_MAX_DEVICES) break;
    }
}

/* ---------------------------------------------------------------- lifecycle */

/* xHCI systems often have a USB Legacy Support capability owned by the
 * firmware.  Until the OS takes ownership, the BIOS may keep the ports for
 * SMM keyboard emulation and the controller may not see the devices. */
static bool legacy_ownership(uint32_t hcc1) {
    uint32_t off = (hcc1 >> 16) & 0xFFFFu;       /* xECP in dwords */
    for (int n = 0; off && n < 64; n++) {
        uint32_t cap = rd32(xh.mmio + (uint64_t)off * 4);
        if ((cap & 0xFFu) == 1) {                 /* USB Legacy Support */
            if (cap & (0xFFu << 16)) {             /* BIOS owns the ports */
                wr32(xh.mmio + (uint64_t)off * 4, cap | (1u << 24));
                uint64_t start = cpu_rdtsc();
                while ((rd32(xh.mmio + (uint64_t)off * 4) & (0xFFu << 16)) &&
                       !expired(start, 1000))
                    cpu_relax();
                if (rd32(xh.mmio + (uint64_t)off * 4) & (0xFFu << 16)) {
                    ksnprintf(xh.info.note, sizeof xh.info.note,
                              "BIOS owns the USB ports");
                    return false;
                }
                /* The OS now owns the ports: clear the SMI enables so
                 * firmware can no longer take the controller into SMM. */
                wr32(xh.mmio + (uint64_t)off * 4 + 4, 0);
                return true;
            }
            /* The OS already owns the ports: make sure the firmware can
             * no longer raise a legacy SMI. */
            wr32(xh.mmio + (uint64_t)off * 4 + 4, 0);
            return true;
        }
        uint32_t next = (cap >> 8) & 0xFFu;
        if (!next) break;
        off += next;
    }
    return true;
}

static bool controller_reset(void) {
    volatile uint8_t *o = opr();
    wr32(o + 0x00, 0);                              /* stop */
    uint64_t start = cpu_rdtsc();
    while (!(rd32(o + 0x04) & 1) && !expired(start, 100)) cpu_relax();
    wr32(o + 0x00, 2);                               /* HCRST, self-clearing */
    start = cpu_rdtsc();
    while ((rd32(o + 0x00) & 2) && !expired(start, 200)) cpu_relax();
    if (rd32(o + 0x00) & 2) return false;
    /* Controller Not Ready clears when the reset has finished. */
    start = cpu_rdtsc();
    while ((rd32(o + 0x04) & (1u << 11)) && !expired(start, 200)) cpu_relax();
    return !(rd32(o + 0x04) & (1u << 11));
}

void xhci_init(void) {
    memset(&xh, 0, sizeof xh);
    ksnprintf(xh.info.note, sizeof xh.info.note, "no xHCI controller");

    const pci_dev_t *pcidev = pci_find_class(0x0C, 0x03, 0x30, 0);
    if (!pcidev) pcidev = pci_find_class(0x0C, 0x03, 0xFF, 0);
    if (!pcidev) return;
    if (pcidev->bar_io[0] || !pcidev->bar_phys[0] || !pcidev->bar_size[0]) {
        ksnprintf(xh.info.note, sizeof xh.info.note, "BAR0 is not MMIO");
        return;
    }

    xh.mmio_size = pcidev->bar_size[0];
    if (xh.mmio_size < 0x1000) xh.mmio_size = 0x1000;
    xh.mmio = paging_map(pcidev->bar_phys[0], (size_t)xh.mmio_size);
    if (!xh.mmio) {
        ksnprintf(xh.info.note, sizeof xh.info.note, "BAR0 did not map");
        return;
    }
    pci_enable(pcidev, false, true, true);

    xh.caplen = rd32(xh.mmio + 0x00) & 0xFF;
    xh.version = rd32(xh.mmio + 0x00) >> 16;
    uint32_t hcs1 = rd32(xh.mmio + 0x04);
    uint32_t hcc1 = rd32(xh.mmio + 0x10);
    xh.dboff = rd32(xh.mmio + 0x14);
    xh.rtsoff = rd32(xh.mmio + 0x18);
    xh.max_slots = hcs1 & 0xFF;
    xh.max_ports = (hcs1 >> 24) & 0xFF;
    bool csz64 = (hcc1 & (1u << 2)) != 0;
    xh.ctx = csz64 ? 64 : 32;
    if (xh.caplen < 0x40 || !xh.dboff || !xh.rtsoff ||
        !xh.max_slots || !xh.max_ports) {
        ksnprintf(xh.info.note, sizeof xh.info.note, "invalid capability registers");
        return;
    }
    if (xh.max_slots > XHCI_MAX_SLOTS) xh.max_slots = XHCI_MAX_SLOTS;
    if (!legacy_ownership(hcc1)) return;

    xh.present = true;
    xh.info.present = true;
    ksnprintf(xh.info.version, sizeof xh.info.version, "xHCI %u.%u",
              (xh.version >> 8) & 0xFF, xh.version & 0xFF);
    xh.info.note[0] = 0;

    if (!controller_reset()) {
        ksnprintf(xh.info.note, sizeof xh.info.note, "reset did not complete");
        xh.present = false;
        xh.info.present = false;
        return;
    }

    xh.dcbaa = page_alloc();
    xh.evt = page_alloc();
    void *cmdr = page_alloc();
    void *erst = page_alloc();
    if (!xh.dcbaa || !xh.evt || !cmdr || !erst) {
        ksnprintf(xh.info.note, sizeof xh.info.note, "no frames for rings");
        xh.cmd.base = cmdr;
        xh.erst = erst;
        rings_free();
        xh.present = false;
        xh.info.present = false;
        return;
    }
    xh.erst = erst;
    memset(xh.dcbaa, 0, 4096);       /* entry 0 is reserved without scratchpads */

    /* A controller may ask for PAGESIZE scratchpad buffers for its own
     * state.  They must exist, and DCBAA[0] must point at their array,
     * before Run/Stop is set. */
    uint32_t hcs2 = rd32(xh.mmio + 0x08);
    xh.scratch_count = ((hcs2 >> 16) & 0x3E0u) | ((hcs2 >> 27) & 0x1Fu);
    if (xh.scratch_count) {
        if (xh.scratch_count > ARRAY_LEN(xh.scratch_pages)) {
            ksnprintf(xh.info.note, sizeof xh.info.note,
                      "too many USB scratchpads");
            rings_free();
            xh.present = false;
            xh.info.present = false;
            return;
        }
        xh.scratch_array = page_alloc();
        if (!xh.scratch_array) {
            ksnprintf(xh.info.note, sizeof xh.info.note,
                      "no frames for USB scratchpads");
            rings_free();
            xh.present = false;
            xh.info.present = false;
            return;
        }
        memset(xh.scratch_array, 0, 4096);
        for (uint32_t i = 0; i < xh.scratch_count; i++) {
            xh.scratch_pages[i] = page_alloc();
            if (!xh.scratch_pages[i]) {
                ksnprintf(xh.info.note, sizeof xh.info.note,
                          "no frames for USB scratchpads");
                rings_free();
                xh.present = false;
                xh.info.present = false;
                return;
            }
            uint64_t a = phys(xh.scratch_pages[i]);
            volatile uint32_t *e = (uint32_t *)(xh.scratch_array + 8 * i);
            e[0] = (uint32_t)a;
            e[1] = (uint32_t)(a >> 32);
        }
        uint32_t *d = (uint32_t *)xh.dcbaa;
        d[0] = (uint32_t)phys(xh.scratch_array);
        d[1] = (uint32_t)(phys(xh.scratch_array) >> 32);
    }

    ring_init(&xh.cmd, cmdr);
    xh.evt_addr = phys(xh.evt);
    xh.evt_idx = 0;
    xh.evt_size = TRBS;
    xh.evt_pcs = true;

    volatile uint8_t *o = opr();
    wr32(o + 0x30, (uint32_t)phys(xh.dcbaa));
    wr32(o + 0x34, (uint32_t)(phys(xh.dcbaa) >> 32));
    wr32(o + 0x38, xh.max_slots);
    wr32(o + 0x18, (uint32_t)(xh.cmd.addr | 1));    /* RCS=1 */
    wr32(o + 0x1c, (uint32_t)(xh.cmd.addr >> 32));

    wr32(erst + 0, (uint32_t)xh.evt_addr);
    wr32(erst + 4, (uint32_t)(xh.evt_addr >> 32));
    wr32(erst + 8, TRBS);
    wr32(erst + 12, 0);
    wr32(rt() + 0x20 + 0x08, 1);                    /* ERSTSZ */
    wr32(rt() + 0x20 + 0x10, (uint32_t)phys(erst)); /* ERSTBA low */
    wr32(rt() + 0x20 + 0x14, (uint32_t)(phys(erst) >> 32));
    wr32(rt() + 0x20 + 0x18, (uint32_t)xh.evt_addr);
    wr32(rt() + 0x20 + 0x1c, (uint32_t)(xh.evt_addr >> 32));

    wr32(o + 0x00, 1 | 4);                           /* RS + INTE */
    uint64_t start = cpu_rdtsc();
    while ((rd32(o + 0x04) & 1) && !expired(start, 200)) cpu_relax();
    if (rd32(o + 0x04) & 1) {
        ksnprintf(xh.info.note, sizeof xh.info.note, "controller did not run");
        rings_free();
        xh.present = false;
        xh.info.present = false;
        return;
    }
    xh.running = true;

    enumerate();
    if (xh.info.ports && !xh.ndev)
        fail_note("ports present, no HID boot device");

    kprintf("[ ok ] usb: %s, %lu port(s), %d HID device(s): %d keyboard, %d mouse\n",
            xh.info.version, (unsigned long)xh.max_ports, xh.ndev,
            xh.info.keyboards, xh.info.mice);
    if (xh.info.note[0])
        kprintf("[ .. ] usb: %s\n", xh.info.note);
}

void xhci_shutdown(void) {
    if (!xh.present) return;
    if (xh.running) {
        wr32(opr() + 0x00, 0);                   /* stop the controller */
        uint64_t start = cpu_rdtsc();
        while (!(rd32(opr() + 0x04) & 1) && !expired(start, 200)) cpu_relax();
        xh.running = false;
        if (!(rd32(opr() + 0x04) & 1)) {
            /* The controller did not halt: freeing its DMA now could
             * corrupt memory it still reads.  Keep the rings and devices
             * for a later retry instead of pulling memory from a live
             * controller. */
            ksnprintf(xh.info.note, sizeof xh.info.note,
                      "controller did not halt; DMA kept");
            return;
        }
    }
    for (int i = 0; i < XHCI_MAX_DEVICES; i++)
        device_release(&xh.dev[i]);
    rings_free();
    xh.present = false;
    xh.ndev = 0;
    xh.info.devices = 0;
    xh.info.keyboards = xh.info.mice = 0;
}

void xhci_poll(void) {
    if (!xh.present || !xh.running) return;
    events_drain();

    uint64_t now = arch_ticks_ms();
    for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
        usb_dev_t *d = &xh.dev[i];
        if (!d->used || !d->ready || d->is_mouse || !d->repeat_on) continue;
        if (now < d->repeat_at) continue;
        /* A held key has to repeat here: a boot-protocol keyboard sends
         * one report on change and stays silent while the key is down. */
        hid_emit(d->repeat_key, d->repeat_mods);
        d->repeat_at = now + 50;
    }
}

const xhci_info_t *xhci_info(void) {
    xh.info.devices = xh.ndev;
    return &xh.info;
}


