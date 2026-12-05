/* Spiral - native journalled filesystem.  Implemented by the storage work. */
#include "part.h"

struct spiralfs { int unused; };

__attribute__((weak)) int spiralfs_format(block_dev_t *dev, uint64_t start_lba, uint64_t sectors) {
    UNUSED(dev); UNUSED(start_lba); UNUSED(sectors);
    return -ENOSYS;
}

__attribute__((weak)) spiralfs_t *spiralfs_mount(block_dev_t *dev, uint64_t start_lba, uint64_t sectors) {
    UNUSED(dev); UNUSED(start_lba); UNUSED(sectors);
    return NULL;
}

__attribute__((weak)) void spiralfs_unmount(spiralfs_t *fs) { UNUSED(fs); }

__attribute__((weak)) int spiralfs_import_tree(spiralfs_t *fs, fs_node *root) {
    UNUSED(fs); UNUSED(root);
    return -ENOSYS;
}

__attribute__((weak)) int spiralfs_export_tree(spiralfs_t *fs, fs_node *root) {
    UNUSED(fs); UNUSED(root);
    return -ENOSYS;
}

__attribute__((weak)) int spiralfs_statfs(spiralfs_t *fs, uint64_t *blocks, uint64_t *free_blocks,
                                         uint64_t *files, uint64_t *journal_replays) {
    UNUSED(fs); UNUSED(blocks); UNUSED(free_blocks); UNUSED(files); UNUSED(journal_replays);
    return -ENOSYS;
}

__attribute__((weak)) bool spiralfs_selftest(void) { return false; }
