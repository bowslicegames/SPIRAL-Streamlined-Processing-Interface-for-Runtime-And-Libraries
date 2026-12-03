/* Spiral - NVMe disk driver, polled
 *
 * A minimal NVM controller: one admin queue pair, one I/O queue pair and one
 * command at a time.  Completion is polled through the phase bit, so no
 * interrupt vector or MSI is needed.  Every transfer is one 4 KiB command
 * through a bounce page; 512-byte requests on a 4K-native namespace are
 * read-modify-written so the block layer above always sees 512-byte sectors.
 *
 * Queues and buffers are the kernel's identity-mapped pages, so the virtual
 * address handed to the controller is also its physical address.
 */
#include "nvme.h"
#include "block.h"
#include "pci.h"
#include "paging.h"

#define NVME_CAP   0x00
#define NVME_VS    0x08
#define NVME_CC    0x14
#define NVME_CSTS  0x1C
#define NVME_AQA   0x24
#define NVME_ASQ   0x28
#define NVME_ACQ   0x30
#define NVME_DBS   0x1000

#define CC_EN      (1u << 0)
#define CC_CSS_NVM (0u << 4)
#define CC_MPS_4K  (0u << 7)
#define CC_IOSQES  (6u << 16)
#define CC_IOCQES  (4u << 20)
#define CSTS_RDY   (1u << 0)

#define Q_ENTRIES 16
#define CMD_OP_WRITE  0x01
#define CMD_OP_READ   0x02
#define CMD_OP_FLUSH  0x00
#define CMD_OP_CREATE_SQ 0x01
#define CMD_OP_CREATE_CQ 0x05
#define CMD_OP_IDENTIFY  0x06

typedef struct {
    volatile uint8_t *mmio;
    uint32_t dstrd;
    uint32_t sq_tail;
    uint32_t cq_head;
    uint8_t  cq_phase;
    uint32_t adm_tail;
    uint32_t adm_head;
    uint8_t  adm_phase;
    uint16_t cid;
    uint64_t sq_phys, cq_phys;
    uint64_t sectors;      /* 512-byte sectors */
    uint32_t lba_shift;    /* 9 for 512-byte, 12 for 4K namespaces */
    uint32_t nsid;
    bool     ready;
    int      block;
    char     name[16];
    char     model[44];
    uint64_t reads, writes;
} nvme_ctrl_t;

static nvme_ctrl_t ctrl;
static uint64_t *admin_sq, *admin_cq;
static uint64_t *io_sq, *io_cq;
static uint8_t *bounce;

static inline uint32_t nr32(uint32_t off) {
    return *(volatile uint32_t *)(ctrl.mmio + off);
}
static inline void nw32(uint32_t off, uint32_t v) {
    *(volatile uint32_t *)(ctrl.mmio + off) = v;
}
static inline uint64_t nr64(uint32_t off) {
    uint64_t v;
    memcpy(&v, (const void *)(ctrl.mmio + off), 8);
    return v;
}
static inline void nw64(uint32_t off, uint64_t v) {
    memcpy((void *)(ctrl.mmio + off), &v, 8);
}

static void doorbell(uint32_t qid, uint32_t value, bool completion) {
    uint32_t stride = 1u << (ctrl.dstrd + 2);
    uint32_t off = NVME_DBS + (2u * qid + (completion ? 1u : 0u)) * stride;
    *(volatile uint32_t *)(ctrl.mmio + off) = value;
}

/* Submit one command and poll its completion; `result` receives DW0. */
static bool submit(uint64_t *sq, uint64_t *cq, uint32_t qid, uint32_t *tail,
                   uint32_t *head, uint8_t *phase, const uint32_t cmd[16],
                   uint32_t *result) {
    memcpy(sq + *tail * 8, cmd, 64);
    __asm__ volatile("sfence" ::: "memory");
    *tail = (*tail + 1) % Q_ENTRIES;
    doorbell(qid, *tail, false);

    for (uint32_t spin = 0; spin < 8000000; spin++) {
        /* Completion entry: DW0 result, DW1 reserved, DW2 SQHD/SQID, DW3
         * CID (15:0), phase (16), status (30:17). */
        volatile uint32_t *cq32 = (volatile uint32_t *)cq;
        uint32_t dw3 = cq32[*head * 4 + 3];
        uint16_t cid = (uint16_t)(dw3 & 0xFFFFu);
        uint8_t  p = (uint8_t)((dw3 >> 16) & 1u);
        uint16_t status = (uint16_t)((dw3 >> 17) & 0x7FFFu);
        (void)cid;
        if (p == *phase) {
            uint32_t dw0 = cq32[*head * 4];
            *head = (*head + 1) % Q_ENTRIES;
            if (!*head) *phase ^= 1u;
            doorbell(qid, *head, true);
            if (result) *result = dw0;
            return status == 0;
        }
        cpu_relax();
    }
    return false;
}

static void build_cmd(uint32_t cmd[16], uint8_t opcode, uint32_t nsid,
                      uint64_t prp1, uint32_t cdw10, uint32_t cdw11,
                      uint32_t cdw12) {
    memset(cmd, 0, 64);
    cmd[0] = (uint32_t)opcode | ((uint32_t)ctrl.cid++ << 16);
    cmd[1] = nsid;
    cmd[6] = (uint32_t)prp1;
    cmd[7] = (uint32_t)(prp1 >> 32);
    cmd[10] = cdw10;
    cmd[11] = cdw11;
    cmd[12] = cdw12;
}

static bool io_cmd(uint8_t opcode, uint64_t lba, uint32_t nlb,
                   uint32_t *result) {
    uint32_t cmd[16];
    build_cmd(cmd, opcode, ctrl.nsid, (uint64_t)(uintptr_t)bounce,
              (uint32_t)lba, (uint32_t)(lba >> 32), nlb);
    return submit(io_sq, io_cq, 1, &ctrl.sq_tail, &ctrl.cq_head,
                  &ctrl.cq_phase, cmd, result);
}

static bool wait_ready(bool ready) {
    for (uint32_t i = 0; i < 3000000; i++) {
        bool up = (nr32(NVME_CSTS) & CSTS_RDY) != 0;
        if (up == ready) return true;
        arch_sleep_ms(1);
    }
    return false;
}

static void nvme_trim(char *s, size_t cap) {
    size_t n = strnlen(s, cap);
    while (n && (s[n - 1] == ' ' || s[n - 1] == 0)) s[--n] = 0;
}

/* ------------------------------------------------------------------ xfer */

static bool read_blocks(uint64_t lba, uint32_t sectors, void *buf) {
    uint8_t *out = buf;
    if (ctrl.lba_shift == 12) {
        /* 4K namespace: a command reads one 4K LBA, so 512-byte requests
         * are sliced out of the containing block. */
        while (sectors) {
            uint64_t base = lba >> 3;
            uint32_t offset = (uint32_t)(lba & 7);
            uint32_t n = 8 - offset;
            if (n > sectors) n = sectors;
            if (!io_cmd(CMD_OP_READ, base, 0, NULL)) return false;
            memcpy(out, bounce + offset * 512, n * 512);
            out += n * 512;
            lba += n;
            sectors -= n;
        }
        return true;
    }
    while (sectors) {
        uint32_t n = sectors > 8 ? 8 : sectors;
        if (!io_cmd(CMD_OP_READ, lba, n - 1, NULL)) return false;
        memcpy(out, bounce, n * 512);
        out += n * 512;
        lba += n;
        sectors -= n;
    }
    return true;
}

static bool write_blocks(uint64_t lba, uint32_t sectors, const void *buf) {
    const uint8_t *in = buf;
    if (ctrl.lba_shift == 12) {
        /* 4K namespace: a partial block is read-modify-written. */
        while (sectors) {
            uint64_t base = lba >> 3;
            uint32_t offset = (uint32_t)(lba & 7);
            uint32_t n = 8 - offset;
            if (n > sectors) n = sectors;
            if (offset == 0 && n == 8) {
                memcpy(bounce, in, 4096);
            } else {
                if (!io_cmd(CMD_OP_READ, base, 0, NULL)) return false;
                memcpy(bounce + offset * 512, in, n * 512);
            }
            if (!io_cmd(CMD_OP_WRITE, base, 0, NULL)) return false;
            in += n * 512;
            lba += n;
            sectors -= n;
        }
        return true;
    }
    while (sectors) {
        uint32_t n = sectors > 8 ? 8 : sectors;
        memcpy(bounce, in, n * 512);
        if (!io_cmd(CMD_OP_WRITE, lba, n - 1, NULL)) return false;
        in += n * 512;
        lba += n;
        sectors -= n;
    }
    return true;
}

static bool nvme_read_op(block_dev_t *b, uint64_t lba, uint32_t count, void *buf) {
    nvme_ctrl_t *c = b->priv;
    bool ok = c && c->ready && read_blocks(lba, count, buf);
    if (ok) c->reads++;
    return ok;
}

static bool nvme_write_op(block_dev_t *b, uint64_t lba, uint32_t count,
                          const void *buf) {
    nvme_ctrl_t *c = b->priv;
    bool ok = c && c->ready && write_blocks(lba, count, buf);
    if (ok) c->writes++;
    return ok;
}

static bool nvme_flush_op(block_dev_t *b) {
    nvme_ctrl_t *c = b->priv;
    if (!c || !c->ready) return false;
    return io_cmd(CMD_OP_FLUSH, 0, 0, NULL);
}

/* ------------------------------------------------------------------ probe */

static bool identify_namespace(uint32_t nsid, uint64_t *sectors, uint32_t *shift) {
    uint32_t cmd[16];
    build_cmd(cmd, CMD_OP_IDENTIFY, nsid, (uint64_t)(uintptr_t)bounce, 0, 0, 0);
    if (!submit(admin_sq, admin_cq, 0, &ctrl.adm_tail, &ctrl.adm_head,
                &ctrl.adm_phase, cmd, NULL))
        return false;

    uint64_t nsze;
    memcpy(&nsze, bounce, 8);
    if (!nsze) return false;
    uint32_t flbas = bounce[26];
    uint32_t index = flbas & 0x0F;
    uint8_t ds = bounce[128 + index * 4 + 2];
    if (ds != 9 && ds != 12) {
        kprintf("\033[1;33m[warn]\033[0m NVMe: %u-byte logical blocks "
                "not supported, disk skipped\n", 1u << ds);
        return false;
    }
    uint64_t count512 = (ds == 9) ? nsze : nsze * 8;
    if (!count512) return false;
    *sectors = count512;
    *shift = ds;
    return true;
}

void nvme_probe(void) {
    memset(&ctrl, 0, sizeof ctrl);
    const pci_dev_t *d = pci_find_class(0x01, 0x08, 0x02, 0);
    if (!d) return;
    if (d->bar_io[0] || !d->bar_phys[0]) return;

    ctrl.mmio = paging_map(d->bar_phys[0], 0x2000);
    if (!ctrl.mmio) {
        kprintf("[warn] NVMe: cannot map the register block\n");
        return;
    }
    pci_enable(d, false, true, true);

    uint64_t cap = nr64(NVME_CAP);
    uint32_t mqes = (uint32_t)(cap & 0xFFFFu) + 1;
    if (mqes < Q_ENTRIES) {
        kprintf("[ .. ] NVMe: only %u queue entries, need %u\n", mqes, Q_ENTRIES);
        return;
    }
    if (!((cap >> 37) & 1u)) {
        kprintf("[ .. ] NVMe: controller does not support the NVM command set\n");
        return;
    }
    ctrl.dstrd = (uint32_t)((cap >> 32) & 0x0F);

    nw32(NVME_CC, 0);
    if (!wait_ready(false)) return;

    admin_sq = page_alloc();
    admin_cq = page_alloc();
    io_sq = page_alloc();
    io_cq = page_alloc();
    bounce = page_alloc();
    if (!admin_sq || !admin_cq || !io_sq || !io_cq || !bounce) return;
    memset(admin_sq, 0, PAGE_SIZE);
    memset(admin_cq, 0, PAGE_SIZE);
    memset(io_sq, 0, PAGE_SIZE);
    memset(io_cq, 0, PAGE_SIZE);
    memset(bounce, 0, PAGE_SIZE);

    nw32(NVME_AQA, (Q_ENTRIES - 1) | ((Q_ENTRIES - 1) << 16));
    /* The address registers are 64-bit but are latched as two 32-bit
     * halves; a single 64-bit store can be lowered to 16-bit accesses by
     * the compiler, which the controller ignores. */
    nw32(NVME_ASQ, (uint32_t)(uintptr_t)admin_sq);
    nw32(NVME_ASQ + 4, (uint32_t)((uint64_t)(uintptr_t)admin_sq >> 32));
    nw32(NVME_ACQ, (uint32_t)(uintptr_t)admin_cq);
    nw32(NVME_ACQ + 4, (uint32_t)((uint64_t)(uintptr_t)admin_cq >> 32));
    nw32(NVME_CC, CC_EN | CC_CSS_NVM | CC_MPS_4K | CC_IOSQES | CC_IOCQES);
    if (!wait_ready(true)) {
        kprintf("[warn] NVMe: controller did not become ready\n");
        return;
    }

    /* Identify controller: model at byte 24, 40 bytes. */
    uint32_t cmd[16];
    ctrl.adm_tail = 0;
    ctrl.adm_head = 0;
    ctrl.adm_phase = 1;
    build_cmd(cmd, CMD_OP_IDENTIFY, 0, (uint64_t)(uintptr_t)bounce, 1, 0, 0);
    if (!submit(admin_sq, admin_cq, 0, &ctrl.adm_tail, &ctrl.adm_head,
                &ctrl.adm_phase, cmd, NULL)) {
        kprintf("[ .. ] NVMe: identify controller failed\n");
        return;
    }
    memcpy(ctrl.model, bounce + 24, 40);
    ctrl.model[40] = 0;
    nvme_trim(ctrl.model, sizeof ctrl.model);
    if (!ctrl.model[0]) strcpy(ctrl.model, "NVMe namespace");

    /* One I/O completion queue and one submission queue, qid 1.  Admin
     * commands keep their own tail/head/phase: the I/O queue state below
     * is only for the namespace commands that follow. */
    ctrl.cq_phase = 1;

    build_cmd(cmd, CMD_OP_CREATE_CQ, 0, (uint64_t)(uintptr_t)io_cq,
              (1u) | (uint32_t)((Q_ENTRIES - 1) << 16), 1u, 0);
    if (!submit(admin_sq, admin_cq, 0, &ctrl.adm_tail, &ctrl.adm_head,
                &ctrl.adm_phase, cmd, NULL)) {
        kprintf("[ .. ] NVMe: create I/O completion queue failed\n");
        return;
    }
    build_cmd(cmd, CMD_OP_CREATE_SQ, 0, (uint64_t)(uintptr_t)io_sq,
              (1u) | (uint32_t)((Q_ENTRIES - 1) << 16),
              (1u << 16) | 1u, 0);
    if (!submit(admin_sq, admin_cq, 0, &ctrl.adm_tail, &ctrl.adm_head,
                &ctrl.adm_phase, cmd, NULL)) {
        kprintf("[ .. ] NVMe: create I/O submission queue failed\n");
        return;
    }

    ctrl.sq_tail = 0;
    ctrl.cq_head = 0;
    ctrl.cq_phase = 1;
    ctrl.nsid = 1;

    uint64_t sectors = 0;
    uint32_t shift = 9;
    if (!identify_namespace(1, &sectors, &shift)) {
        kprintf("[ .. ] NVMe: namespace 1 not usable\n");
        return;
    }

    ctrl.sectors = sectors;
    ctrl.lba_shift = shift;
    ctrl.ready = true;
    ksnprintf(ctrl.name, sizeof ctrl.name, "nvme%d", block_count());

    ctrl.block = block_register("nvme", ctrl.name, ctrl.model, d->bus, d->dev,
                                 d->fn, false, true, ctrl.sectors,
                                 1u << ctrl.lba_shift, &ctrl,
                                 nvme_read_op, nvme_write_op, nvme_flush_op);
    if (ctrl.block < 0) {
        ctrl.ready = false;
        return;
    }
    kprintf("\033[32m[ ok ]\033[0m NVMe: %s, %lu MiB, %u-byte blocks\n",
            ctrl.model, (unsigned long)(ctrl.sectors / 2048), 1u << ctrl.lba_shift);
}
