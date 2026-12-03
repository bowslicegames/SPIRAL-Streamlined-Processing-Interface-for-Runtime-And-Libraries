/* Spiral - Mach-O 64 executable loader (Darwin personality) */
#include "proc.h"

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

static int fail(char *err, size_t errlen, const char *msg) {
    if (errlen) {
        strncpy(err, msg, errlen - 1);
        err[errlen - 1] = 0;
    }
    return -EINVAL;
}

#define LC_SEGMENT_64 0x19u
#define LC_MAIN       0x80000028u

int macho_load(fs_node *file, proc_t *p, char *err, size_t errlen) {
    const uint8_t *d = file->data;
    size_t len = file->size;

    if (!d || len < 32) return fail(err, errlen, "file too small for Mach-O");
    if (rd32(d) != 0xFEEDFACF) return fail(err, errlen, "only little-endian 64-bit Mach-O is supported");
    if (rd32(d + 4) != 0x01000007) return fail(err, errlen, "Mach-O is not x86_64");
    if (rd32(d + 12) != 2) return fail(err, errlen, "Mach-O is not MH_EXECUTE");

    uint32_t ncmds = rd32(d + 16);
    uint32_t sizeofcmds = rd32(d + 20);
    if ((uint64_t)32 + sizeofcmds > len) return fail(err, errlen, "truncated load commands");

    uint64_t text_vmaddr = 0, text_fileoff = 0;
    uint64_t entryoff = 0;
    bool have_entry = false;
    uint64_t off = 32;

    for (uint32_t i = 0; i < ncmds && off + 8 <= len; i++) {
        uint32_t cmd = rd32(d + off);
        uint32_t cmdsize = rd32(d + off + 4);
        if (cmdsize < 8 || off + cmdsize > len) return fail(err, errlen, "bad load command size");

        if (cmd == LC_SEGMENT_64) {
            char segname[17];
            memcpy(segname, d + off + 8, 16);
            segname[16] = 0;
            uint64_t vmaddr = rd64(d + off + 24);
            uint64_t vmsize = rd64(d + off + 32);
            uint64_t fileoff = rd64(d + off + 40);
            uint64_t filesize = rd64(d + off + 48);
            uint32_t initprot = rd32(d + off + 60);

            if (!strcmp(segname, "__TEXT")) {
                text_vmaddr = vmaddr;
                text_fileoff = fileoff;
            }

            bool pagezero = (vmaddr == 0 && filesize == 0);
            if (vmsize && !pagezero) {
                if (vmaddr < USER_BASE || vmaddr + vmsize > USER_LIMIT)
                    return fail(err, errlen, "Mach-O segment outside the user window");
                uint64_t prot = UPROT_READ;
                if (initprot & 2) prot |= UPROT_WRITE;
                if (initprot & 4) prot |= UPROT_EXEC;
                /* Fill the segment writable and non-executable, then
                 * apply its final protection, so an R-X __TEXT
                 * segment can be written without CR0.WP faults. */
                uint64_t load = (prot | UPROT_WRITE) & ~UPROT_EXEC;
                if (user_ensure(vmaddr, vmsize, load) < 0)
                    return fail(err, errlen, "out of user memory for Mach-O segments");
                if (filesize) {
                    if (fileoff > len || filesize > len - fileoff)
                        return fail(err, errlen, "truncated segment");
                    if (user_image_write(vmaddr, d + fileoff, filesize) < 0)
                        return fail(err, errlen, "segment copy failed");
                }
                if (user_protect(vmaddr, vmsize, prot) < 0)
                    return fail(err, errlen, "could not apply segment protections");
            }
        } else if (cmd == LC_MAIN) {
            entryoff = rd64(d + off + 8);
            have_entry = true;
        }
        off += cmdsize;
    }

    if (!have_entry) return fail(err, errlen, "Mach-O has no LC_MAIN entry point");
    if (!text_fileoff && entryoff >= len) return fail(err, errlen, "entry offset outside the file");

    p->entry = text_vmaddr + (entryoff - text_fileoff);
    p->image_base = text_vmaddr;
    p->brk_start = p->brk = 0x60000000ULL;
    p->mmap_next = 0x50000000ULL;

    if (user_ensure(USER_STACK_TOP - 32 * PAGE_SIZE, 32 * PAGE_SIZE,
                    UPROT_READ | UPROT_WRITE) < 0)
        return fail(err, errlen, "no user stack");
    p->user_rsp = USER_STACK_TOP - 16;
    uint64_t zero[2] = { 0, 0 };
    user_copy_to(p->user_rsp, zero, sizeof zero);
    return 0;
}
