/* Spiral - ELF64 executable loader (Linux personality) */
#include "proc.h"

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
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

int elf_load(fs_node *file, proc_t *p, char *err, size_t errlen) {
    const uint8_t *d = file->data;
    size_t len = file->size;

    if (!d || len < 64) return fail(err, errlen, "file is too small to be an ELF");
    if (memcmp(d, "\177ELF", 4)) return fail(err, errlen, "bad ELF magic");
    if (d[4] != 2) return fail(err, errlen, "not a 64-bit ELF");
    if (d[5] != 1) return fail(err, errlen, "big-endian ELF is not supported");

    uint16_t e_type = rd16(d + 16);
    uint16_t e_machine = rd16(d + 18);
    if (e_machine != 0x3E) return fail(err, errlen, "ELF is not x86_64");
    if (e_type != 2) {
        return fail(err, errlen, e_type == 3
                   ? "PIE executable: static-pie relocation is not implemented"
                   : "ELF is not an executable (ET_EXEC required)");
    }

    uint64_t entry = rd64(d + 24);
    uint64_t phoff = rd64(d + 32);
    uint16_t phentsize = rd16(d + 54);
    uint16_t phnum = rd16(d + 56);
    if (phentsize < 56 || phnum == 0) return fail(err, errlen, "ELF has no program headers");
    if (phnum > 512 || phoff > len ||
        (uint64_t)phentsize * phnum > len - phoff)
        return fail(err, errlen, "truncated program headers");

    for (uint16_t i = 0; i < phnum; i++) {
        const uint8_t *ph = d + phoff + (uint64_t)i * phentsize;
        uint32_t type = rd32(ph);
        if (type == 3) {
            return fail(err, errlen, "dynamically linked ELF: an ELF interpreter (ld.so) is required");
        }
    }

    uint64_t max_end = 0;
    int loads = 0;

    for (uint16_t i = 0; i < phnum; i++) {
        const uint8_t *ph = d + phoff + (uint64_t)i * phentsize;
        uint32_t type = rd32(ph);
        if (type != 1) continue;

        uint64_t offset = rd64(ph + 8);
        uint64_t vaddr = rd64(ph + 16);
        uint64_t filesz = rd64(ph + 32);
        uint64_t memsz = rd64(ph + 40);
        uint32_t pflags = rd32(ph + 4);

        if (memsz == 0) continue;
        if (vaddr < USER_BASE || vaddr >= USER_LIMIT || memsz > USER_LIMIT - vaddr) {
            return fail(err, errlen, "segment outside the user address window");
        }
        if (offset > len || filesz > len - offset)
            return fail(err, errlen, "truncated segment data");

        uint64_t prot = UPROT_READ;
        if (pflags & 2) prot |= UPROT_WRITE;
        if (pflags & 1) prot |= UPROT_EXEC;

        /* The loader fills the segment before the process runs, so map it
         * writable and non-executable for the copy and apply the final
         * R/RW/X protections afterwards.  This keeps the guest W^X rule
         * true even while a read-only text segment is being filled. */
        uint64_t load_flags = (prot | UPROT_WRITE) & ~UPROT_EXEC;
        int rc = user_ensure(vaddr, memsz, load_flags);
        if (rc < 0) return fail(err, errlen, "out of user memory while mapping segments");

        if (filesz) {
            rc = user_image_write(vaddr, d + offset, filesz);
            if (rc < 0) return fail(err, errlen, "segment copy failed");
        }
        if (memsz > filesz) {
            rc = user_image_zero(vaddr + filesz, memsz - filesz);
            if (rc < 0) return fail(err, errlen, "segment zero-fill failed");
        }
        if (user_protect(vaddr, memsz, prot) < 0)
            return fail(err, errlen, "could not apply the segment protections");
        if (vaddr + memsz > max_end) max_end = vaddr + memsz;
        loads++;
    }

    if (!loads) return fail(err, errlen, "ELF contains no loadable segments");

    p->entry = entry;
    p->image_base = USER_BASE;
    p->image_size = max_end - USER_BASE;
    p->brk_start = p->brk = ALIGN_UP(max_end, PAGE_SIZE);
    p->mmap_next = 0x50000000ULL;

    p->user_rsp = user_setup_unix_stack(p->argc, p->argv, entry, NULL);
    if (!p->user_rsp) return fail(err, errlen, "could not build the user stack");

    return 0;
}
