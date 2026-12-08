/* Spiral OS arm64 - flat device tree discovery.
 *
 * QEMU passes the device tree in x0.  This is a deliberately small parser:
 * it walks the structure block with bounds checks, handles the root, memory,
 * interrupt controller, PL011, /cpus, /psci and /chosen nodes, and ignores
 * everything else.  Pointers into the blob stay valid because the blob lives
 * in RAM the kernel does not reuse.
 */
#include "arm64.h"

#define FDT_MAGIC       0xD00DFEEDu
#define FDT_BEGIN_NODE  1
#define FDT_END_NODE    2
#define FDT_PROP        3
#define FDT_NOP         4
#define FDT_END         9

#define FDT_MAX_SIZE    (16u * 1024u * 1024u)

platform_t g_platform;

static uint32_t be32(const void *p) {
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return __builtin_bswap32(v);
}

static uint64_t read_cells(const uint8_t *p, unsigned cells) {
    uint64_t v = 0;
    for (unsigned i = 0; i < cells && i < 2; i++) v = (v << 32) | be32(p + 4 * i);
    return v;
}

static void set_string(const char **out, const uint8_t *value, uint32_t len) {
    if (!len || value[len - 1] != 0) return;
    *out = (const char *)value;
}

static void handle_property(const char *node, const char *name,
                            const uint8_t *value, uint32_t len) {
    if (!node[0]) {
        /* Root node. */
        if (!strcmp(name, "model")) set_string(&g_platform.model, value, len);
        else if (!strcmp(name, "compatible")) set_string(&g_platform.compatible, value, len);
        else if (!strcmp(name, "#address-cells") && len >= 4) g_platform.address_cells = be32(value);
        else if (!strcmp(name, "#size-cells") && len >= 4) g_platform.size_cells = be32(value);
        return;
    }

    if (!strncmp(node, "memory", 6)) {
        if (!strcmp(name, "reg")) {
            unsigned ac = g_platform.address_cells, sc = g_platform.size_cells;
            if (ac >= 1 && sc >= 1 && len >= 4 * (ac + sc)) {
                g_platform.ram_base = read_cells(value, ac);
                g_platform.ram_size = read_cells(value + 4 * ac, sc);
            }
        }
        return;
    }

    if (!strncmp(node, "pl011", 5) || !strncmp(node, "uart", 4)) {
        if (!strcmp(name, "reg") && len >= 4 * g_platform.address_cells)
            g_platform.uart_base = read_cells(value, g_platform.address_cells);
        return;
    }

    if (!strncmp(node, "intc", 4)) {
        if (!strcmp(name, "reg") && len >= 4 * g_platform.address_cells) {
            g_platform.gic_dist = read_cells(value, g_platform.address_cells);
            /* The GIC reg property is <dist base, dist size, cpu base, cpu size>,
             * so the CPU interface base follows both cells of the first pair. */
            unsigned pair = g_platform.address_cells + g_platform.size_cells;
            if (len >= 4 * 2 * pair)
                g_platform.gic_cpu = read_cells(value + 4 * pair,
                                                g_platform.address_cells);
        }
        return;
    }

    if (!strcmp(node, "psci")) {
        if (!strcmp(name, "method")) set_string(&g_platform.psci_method, value, len);
        return;
    }

    if (!strcmp(node, "chosen")) {
        if (!strcmp(name, "bootargs")) set_string(&g_platform.bootargs, value, len);
        return;
    }
}

void fdt_init(uint64_t dtb) {
    memset(&g_platform, 0, sizeof g_platform);
    g_platform.address_cells = 2;
    g_platform.size_cells = 2;
    g_platform.uart_base = ARM64_DEFAULT_UART;
    g_platform.gic_dist = ARM64_DEFAULT_GICD;
    g_platform.gic_cpu = ARM64_DEFAULT_GICC;
    g_platform.cpu_count = 0;

    if (!dtb) return;

    const uint8_t *base = (const uint8_t *)dtb;
    if (be32(base) != FDT_MAGIC) return;

    uint32_t total = be32(base + 4);
    uint32_t struct_off = be32(base + 8);
    uint32_t strings_off = be32(base + 12);
    uint32_t struct_size = be32(base + 36);
    uint32_t strings_size = be32(base + 32);

    if (total < 40 || total > FDT_MAX_SIZE) return;
    if (struct_off > total || struct_size > total - struct_off) return;
    if (strings_off > total || strings_size > total - strings_off) return;

    g_platform.have_dtb = true;
    g_platform.dtb_size = total;

    const uint8_t *p = base + struct_off;
    const uint8_t *end = p + struct_size;
    const char *strings = (const char *)(base + strings_off);
    char node[64] = {0};
    unsigned depth = 0;

    while (p + 4 <= end) {
        uint32_t token = be32(p);
        p += 4;

        if (token == FDT_BEGIN_NODE) {
            const char *name = (const char *)p;
            size_t n = strnlen(name, (size_t)(end - p));
            if (p + n >= end) break;
            p += (n + 4) & ~(size_t)3;
            depth++;

            if (depth == 2) {
                size_t copy = n < sizeof node - 1 ? n : sizeof node - 1;
                memcpy(node, name, copy);
                node[copy] = 0;
            } else if (depth == 3 && !strcmp(node, "cpus") &&
                       !strncmp(name, "cpu@", 4)) {
                g_platform.cpu_count++;
            }
            continue;
        }

        if (token == FDT_END_NODE) {
            if (!depth) break;
            if (depth == 2) node[0] = 0;
            depth--;
            continue;
        }

        if (token == FDT_PROP) {
            if (p + 8 > end) break;
            uint32_t len = be32(p);
            uint32_t name_off = be32(p + 4);
            p += 8;
            if (p + len > end || name_off >= strings_size) break;

            const char *name = strings + name_off;
            if (memchr(name, 0, strings_size - name_off)) {
                if (depth == 1 || depth == 2)
                    handle_property(node, name, p, len);
            }
            p += (len + 3) & ~(uint32_t)3;
            continue;
        }

        if (token == FDT_NOP) continue;
        break;
    }

    /* The root node has no name, so an empty node string means the tree was
     * parsed far enough to fill the root properties. */
    if (!g_platform.cpu_count) g_platform.cpu_count = 1;
    if (!g_platform.ram_size) {
        /* Keep the parser honest: no memory node means no usable RAM map. */
        g_platform.have_dtb = false;
    }
}
