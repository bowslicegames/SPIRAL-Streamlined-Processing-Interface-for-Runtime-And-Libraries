/* Spiral - PCI 802.11 test-radio transport
 *
 * QEMU has no 802.11 NIC.  Its ivshmem-plain device (1af4:1110) exposes a
 * shared-memory BAR that a host process can map at the same time.  This driver
 * uses that BAR as a frame transport: the guest writes a complete 802.11 frame
 * and a host radio peer replies with a frame.  It is a real PCI driver with a
 * real frame path, but it is a test radio, not a hardware Wi-Fi driver.
 */
#include "wifi.h"
#include "wifi80211.h"
#include "pci.h"
#include "paging.h"

#define WIFI_PCI_VENDOR 0x1AF4
#define WIFI_PCI_DEVICE 0x1110
#define WIFI_SHM_SIZE   0x100000u

#define SHM_MAGIC        0x49464957u   /* "WIFI" little-endian */
#define SHM_VERSION      1u
#define SHM_OFF_MAGIC    0
#define SHM_OFF_VERSION  4
#define SHM_OFF_HOST_SEQ 8
#define SHM_OFF_GUEST_SEQ 12
#define SHM_OFF_TX_LEN   16
#define SHM_OFF_RX_LEN   18
#define SHM_OFF_READY    20
#define SHM_OFF_RADIO    21
#define SHM_OFF_HOST_MAC 22
#define SHM_OFF_CHANNEL  28
#define SHM_OFF_TX       64
#define SHM_OFF_RX       (SHM_OFF_TX + WIFI_80211_MAX)
#define SHM_FRAME_MAX    WIFI_80211_MAX

static volatile uint8_t *shm;
static bool mapped;
static bool ready;

static inline void fence(void) { __asm__ volatile("mfence" ::: "memory"); }

static inline uint32_t shm_read32(size_t off) {
    return *(volatile uint32_t *)(shm + off);
}

static inline void shm_write32(size_t off, uint32_t v) {
    *(volatile uint32_t *)(shm + off) = v;
}

static inline uint16_t shm_read16(size_t off) {
    return *(volatile uint16_t *)(shm + off);
}

static inline void shm_write16(size_t off, uint16_t v) {
    *(volatile uint16_t *)(shm + off) = v;
}

static bool wait_ready(uint32_t timeout_ms) {
    uint64_t end = arch_ticks_ms() + timeout_ms;
    while (arch_ticks_ms() < end) {
        if (shm_read32(SHM_OFF_MAGIC) == SHM_MAGIC &&
            shm[SHM_OFF_READY] == 0xA5 && shm[SHM_OFF_RADIO] == 0x11) {
            ready = true;
            return true;
        }
        cpu_relax();
    }
    return false;
}

bool wifi_pci_init(void) {
    if (mapped) return ready;
    const pci_dev_t *d = pci_find_id(WIFI_PCI_VENDOR, WIFI_PCI_DEVICE, 0);
    if (!d || d->bar_io[2] || !d->bar_phys[2] || d->bar_size[2] < WIFI_SHM_SIZE)
        return false;
    pci_enable(d, false, true, true);
    shm = paging_map(d->bar_phys[2], WIFI_SHM_SIZE);
    if (!shm) return false;
    mapped = true;
    /* The host peer starts before QEMU, so this usually succeeds at once.  A
     * short wait covers the peer being started just after QEMU. */
    if (!wait_ready(300)) {
        ready = false;
        return false;
    }
    /* Start clean even if the shared file survived an earlier boot. */
    shm_write32(SHM_OFF_GUEST_SEQ, shm_read32(SHM_OFF_HOST_SEQ));
    return true;
}

bool wifi_pci_ready(void) { return mapped && ready; }

long wifi_pci_send(const void *frame, size_t len, void *reply, size_t cap,
                   uint32_t timeout_ms) {
    if (!mapped || !ready || !frame || !reply) return -1;
    if (len < WIFI_80211_HDR + WIFI_80211_FCS || len > SHM_FRAME_MAX ||
        cap < WIFI_80211_HDR + WIFI_80211_FCS)
        return -1;

    uint32_t seq = shm_read32(SHM_OFF_GUEST_SEQ) + 1;
    memcpy((void *)(shm + SHM_OFF_TX), frame, len);
    shm_write16(SHM_OFF_TX_LEN, (uint16_t)len);
    fence();
    shm_write32(SHM_OFF_GUEST_SEQ, seq);
    fence();

    uint64_t end = arch_ticks_ms() + timeout_ms;
    while (arch_ticks_ms() < end) {
        if (shm_read32(SHM_OFF_HOST_SEQ) == seq) {
            uint16_t n = shm_read16(SHM_OFF_RX_LEN);
            if (n > cap || n > SHM_FRAME_MAX) return -1;
            if (n) memcpy(reply, (const void *)(shm + SHM_OFF_RX), n);
            return n;
        }
        cpu_relax();
    }
    return -1;
}
