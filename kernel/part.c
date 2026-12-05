/* Spiral - MBR/GPT partition tables.  Implemented by the storage work. */
#include "part.h"

__attribute__((weak)) int part_scan(block_dev_t *dev, part_entry_t *out, int max, bool *table_gpt) {
    UNUSED(dev); UNUSED(out); UNUSED(max); UNUSED(table_gpt);
    return -ENOSYS;
}

__attribute__((weak)) int part_write(block_dev_t *dev, const part_entry_t *parts, int n) {
    UNUSED(dev); UNUSED(parts); UNUSED(n);
    return -ENOSYS;
}

__attribute__((weak)) int part_format_single(block_dev_t *dev, const char *name) {
    UNUSED(dev); UNUSED(name);
    return -ENOSYS;
}

__attribute__((weak)) bool part_selftest(void) { return false; }
