/* Spiral - PE32+ loader and import binder (Windows personality) */
#include "proc.h"
#include "win32.h"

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

#define THUNK_BASE 0x00800000ULL
#define THUNK_SIZE 32
#define CMDLINE_BASE 0x00801000ULL

static void build_thunks(proc_t *p) {
    if (user_ensure(THUNK_BASE, PAGE_SIZE, UPROT_READ | UPROT_WRITE) < 0) return;
    for (int id = 0; id < WIN32_COUNT; id++) {
        uint8_t code[THUNK_SIZE];
        memset(code, 0x90, sizeof code);
        int k = 0;
        code[k++] = 0x57;                                  /* push rdi        */
        code[k++] = 0x48; code[k++] = 0x89; code[k++] = 0xCF; /* mov rdi, rcx */
        code[k++] = 0x48; code[k++] = 0x89; code[k++] = 0xD6; /* mov rsi, rdx */
        code[k++] = 0x4C; code[k++] = 0x89; code[k++] = 0xC2; /* mov rdx, r8  */
        code[k++] = 0x4D; code[k++] = 0x89; code[k++] = 0xCA; /* mov r10, r9  */
        code[k++] = 0xB8;                                  /* mov eax, id  */
        code[k++] = (uint8_t)(id & 0xFF);
        code[k++] = (uint8_t)((id >> 8) & 0xFF);
        code[k++] = 0;
        code[k++] = 0;
        code[k++] = 0x0F; code[k++] = 0x05;                /* syscall      */
        code[k++] = 0x5F;                                  /* pop rdi      */
        code[k++] = 0xC3;                                  /* ret          */
        user_copy_to(THUNK_BASE + (uint64_t)id * THUNK_SIZE, code, sizeof code);
    }
    user_protect(THUNK_BASE, PAGE_SIZE, UPROT_READ | UPROT_EXEC);
    p->thunk_base = THUNK_BASE;
}

/* RVA -> file offset through the section table (headers map 1:1). */
static uint32_t rva_to_off(const uint8_t *sh, int nsec, uint32_t rva) {
    for (int i = 0; i < nsec; i++) {
        const uint8_t *s = sh + i * 40;
        uint32_t vsize = rd32(s + 8), va = rd32(s + 12);
        uint32_t rawsize = rd32(s + 16), rawptr = rd32(s + 20);
        uint32_t span = rawsize ? rawsize : vsize;
        if (rva >= va && rva < va + span) return rawptr + (rva - va);
    }
    return rva;
}

static int resolve_imports(const uint8_t *d, size_t len, uint64_t base, proc_t *p,
                           const uint8_t *opt, const uint8_t *sh, int nsec,
                           char *err, size_t errlen) {
    uint32_t ndirs = rd32(opt + 108);
    if (ndirs < 2) return 0;
    uint32_t imp_rva = rd32(opt + 112 + 1 * 8);
    uint32_t imp_size = rd32(opt + 112 + 1 * 8 + 4);
    if (!imp_rva || !imp_size) return 0;
    uint32_t imp_off = rva_to_off(sh, nsec, imp_rva);
    if ((uint64_t)imp_off + imp_size > len) return fail(err, errlen, "truncated import directory");

    const uint8_t *desc = d + imp_off;
    int imported = 0;

    for (int di = 0; di < 64; di++, desc += 20) {
        if ((uint64_t)(desc - d) + 20 > len) break;
        uint32_t oft = rd32(desc + 0);
        uint32_t name_rva = rd32(desc + 12);
        uint32_t ft = rd32(desc + 16);
        if (!name_rva && !ft) break;
        uint32_t name_off = rva_to_off(sh, nsec, name_rva);
        if ((uint64_t)name_off + 1 > len) return fail(err, errlen, "bad import DLL name");

        uint64_t thunk_off = rva_to_off(sh, nsec, oft ? oft : ft);

        for (int ti = 0; ti < 256; ti++) {
            uint64_t toff = thunk_off + (uint64_t)ti * 8;
            if (toff + 8 > len) break;
            uint64_t entry = rd64(d + toff);
            if (!entry) break;

            char fname[128];
            fname[0] = 0;
            if (entry & 0x8000000000000000ULL) {
                ksnprintf(fname, sizeof fname, "#%lu", (unsigned long)(entry & 0xFFFF));
            } else {
                uint32_t hint_off = rva_to_off(sh, nsec, (uint32_t)(entry & 0x7FFFFFFF));
                if ((uint64_t)hint_off + 2 >= len) return fail(err, errlen, "bad import name RVA");
                const char *n = (const char *)(d + hint_off + 2);
                size_t max = len - (hint_off + 2), k = 0;
                while (k < max && n[k]) k++;
                if (k == max) return fail(err, errlen, "unterminated import name");
                if (k >= sizeof fname) k = sizeof fname - 1;
                memcpy(fname, n, k);
                fname[k] = 0;
            }

            int api = win32_lookup(fname);
            if (api < 0) {
                ksnprintf(err, errlen, "unresolved import %s", fname);
                return -ENOSYS;
            }
            uint64_t iat_va = base + ft + (uint64_t)ti * 8;
            uint64_t stub = THUNK_BASE + (uint64_t)api * THUNK_SIZE;
            /* The section is already protected by the time the import
             * address table is bound; it is data, so make its page
             * writable and never executable for this fixup. */
            if (user_protect(iat_va, 8, UPROT_READ | UPROT_WRITE) < 0)
                return fail(err, errlen, "IAT page is not writable");
            if (user_copy_to(iat_va, &stub, 8) < 0)
                return fail(err, errlen, "IAT write failed");
            imported++;
        }
    }
    return imported;
}

int pe_load(fs_node *file, proc_t *p, char *err, size_t errlen) {
    const uint8_t *d = file->data;
    size_t len = file->size;

    if (!d || len < 0x40) return fail(err, errlen, "file too small for PE");
    if (d[0] != 'M' || d[1] != 'Z') return fail(err, errlen, "missing MZ header");

    uint32_t pe = rd32(d + 0x3C);
    if ((uint64_t)pe + 24 > len || memcmp(d + pe, "PE\0\0", 4))
        return fail(err, errlen, "missing PE signature");

    uint16_t machine = rd16(d + pe + 4);
    uint16_t nsec = rd16(d + pe + 6);
    uint16_t optsize = rd16(d + pe + 20);
    const uint8_t *opt = d + pe + 24;

    if (machine != 0x8664) return fail(err, errlen, "PE is not x86_64");
    if ((uint64_t)(opt - d) + optsize > len) return fail(err, errlen, "truncated optional header");
    if (rd16(opt) != 0x20B) return fail(err, errlen, "only PE32+ is supported");

    uint32_t entry_rva = rd32(opt + 16);
    uint64_t image_base = rd64(opt + 24);
    uint32_t size_of_image = rd32(opt + 56);
    uint32_t size_of_headers = rd32(opt + 60);

    if (size_of_image == 0 || size_of_image > 64 * 1024 * 1024)
        return fail(err, errlen, "implausible image size");

    uint64_t base = image_base;
    if (base < USER_BASE || base + size_of_image > 0x50000000ULL || (base & 0xFFF))
        base = USER_BASE;

    if (user_ensure(base, size_of_image, UPROT_READ | UPROT_WRITE) < 0)
        return fail(err, errlen, "out of user memory for the PE image");

    if (size_of_headers > len) size_of_headers = (uint32_t)len;
    user_image_write(base, d, size_of_headers);

    const uint8_t *sh = opt + optsize;
    if ((uint64_t)(sh - d) + (uint64_t)nsec * 40 > len)
        return fail(err, errlen, "truncated section table");

    for (int i = 0; i < nsec; i++) {
        const uint8_t *s = sh + i * 40;
        uint32_t vsize = rd32(s + 8);
        uint32_t va = rd32(s + 12);
        uint32_t rawsize = rd32(s + 16);
        uint32_t rawptr = rd32(s + 20);
        uint32_t chars = rd32(s + 36);

        uint32_t total = vsize > rawsize ? vsize : rawsize;
        if (!total) continue;
        if ((uint64_t)va + total > size_of_image) continue;
        if (rawsize && (uint64_t)rawptr + rawsize <= len) {
            if (user_image_write(base + va, d + rawptr, rawsize) < 0)
                return fail(err, errlen, "section copy failed");
        }
        uint64_t prot = UPROT_READ;
        if (chars & 0x80000000u) prot |= UPROT_WRITE;
        if (chars & 0x20000000u) prot |= UPROT_EXEC;
        user_protect(base + va, total, prot);
    }

    build_thunks(p);

    if (user_ensure(CMDLINE_BASE, PAGE_SIZE, UPROT_READ | UPROT_WRITE) < 0)
        return fail(err, errlen, "no page for the command line");
    char cmdline[200];
    strncpy(cmdline, p->cmdline, sizeof cmdline - 1);
    cmdline[sizeof cmdline - 1] = 0;
    user_copy_to(CMDLINE_BASE, cmdline, strlen(cmdline) + 1);
    p->command_line_addr = CMDLINE_BASE;

    int imported = resolve_imports(d, len, base, p, opt, sh, nsec, err, errlen);
    if (imported < 0) return imported;

    if (user_ensure(USER_STACK_TOP - 32 * PAGE_SIZE, 32 * PAGE_SIZE,
                    UPROT_READ | UPROT_WRITE) < 0)
        return fail(err, errlen, "no user stack");
    uint64_t sp = USER_STACK_TOP - 8;
    uint64_t zero = 0;
    user_copy_to(sp, &zero, 8);

    p->entry = base + entry_rva;
    p->user_rsp = sp;
    p->image_base = base;
    p->image_size = size_of_image;
    p->brk_start = p->brk = ALIGN_UP(base + size_of_image, PAGE_SIZE);
    p->mmap_next = 0x50000000ULL;

    if (entry_rva >= size_of_image) return fail(err, errlen, "entry point outside the image");
    return 0;
}
