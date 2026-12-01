/* Spiral - Android personality: APK/ZIP reader and a Dalvik (DEX) VM.
 *
 * The VM parses real dex 035 files, walks class_data to find method bodies and
 * interprets Dalvik bytecode in ring 0 (the sandbox for this persona is the
 * DEX verifier/interpreter itself: no native frames, no pointers from the
 * bytecode, every register access bounds-checked against registers_size).
 *
 * Supported surface: moves, constants, const-string, sget-object of
 * System.out, integer arithmetic (3-addr, 2-addr and literal forms), branches,
 * static/direct/virtual invocation of methods defined in the same dex, and the
 * PrintStream.print/println calls that make a console app observable.
 */
#include "proc.h"

#define DEX_MAX_METHODS 256
#define DEX_MAX_REGS    64
#define DEX_MAX_DEPTH   8
#define DEX_STEP_LIMIT  400000

#define TAG_MASK 0xC000000000000000ULL
#define TAG_STR  0x4000000000000000ULL
#define TAG_OUT  0x8000000000000000ULL

typedef struct {
    uint32_t method_idx;
    uint32_t code_off;
} dex_code_t;

typedef struct {
    const uint8_t *d;
    size_t len;
    uint32_t nstr, stroff;
    uint32_t ntype, typeoff;
    uint32_t nproto, protooff;
    uint32_t nfield, fieldoff;
    uint32_t nmeth, methoff;
    uint32_t nclass, classoff;
    dex_code_t code[DEX_MAX_METHODS];
    int ncode;
    stream_t *out;
    char err[192];
} dex_t;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int dx_fail(dex_t *dx, const char *msg) {
    strncpy(dx->err, msg, sizeof dx->err - 1);
    dx->err[sizeof dx->err - 1] = 0;
    return -1;
}

static uint32_t uleb(const uint8_t **pp, const uint8_t *end) {
    uint32_t v = 0;
    int shift = 0;
    while (*pp < end && shift < 35) {
        uint8_t b = *(*pp)++;
        v |= (uint32_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) break;
        shift += 7;
    }
    return v;
}

static const char *dx_string(dex_t *dx, uint32_t idx) {
    if (idx >= dx->nstr) return NULL;
    uint32_t off = rd32(dx->d + dx->stroff + idx * 4);
    if (off >= dx->len) return NULL;
    /* string_data_item: uleb128 utf16 length, then NUL-terminated MUTF-8 */
    while (off < dx->len && (dx->d[off] & 0x80)) off++;
    if (off >= dx->len) return NULL;
    off++;
    if (off >= dx->len) return NULL;
    for (uint32_t i = off; i < dx->len; i++)
        if (!dx->d[i]) return (const char *)(dx->d + off);
    return NULL;
}

static int64_t dx_int(uint64_t v) { return (int64_t)(int32_t)(uint32_t)v; }

static const char *dx_type(dex_t *dx, uint32_t idx) {
    if (idx >= dx->ntype) return NULL;
    return dx_string(dx, rd32(dx->d + dx->typeoff + idx * 4));
}

static void dx_build_code(dex_t *dx) {
    dx->ncode = 0;
    for (uint32_t i = 0; i < dx->nclass; i++) {
        const uint8_t *cd = dx->d + dx->classoff + (size_t)i * 32;
        if ((size_t)(cd - dx->d) + 32 > dx->len) break;
        uint32_t cdoff = rd32(cd + 24);
        if (!cdoff || cdoff >= dx->len) continue;
        const uint8_t *p = dx->d + cdoff, *end = dx->d + dx->len;
        /* direct and virtual lists each restart their method index diff */
        {
            uint32_t sf = uleb(&p, end), inf = uleb(&p, end);
            uint32_t dm = uleb(&p, end), vm = uleb(&p, end);
            for (uint32_t k = 0; k < sf + inf && p < end; k++) { uleb(&p, end); uleb(&p, end); }
            uint32_t midx = 0;
            for (uint32_t k = 0; k < dm && p < end; k++) {
                midx += uleb(&p, end);
                uleb(&p, end);
                uint32_t code = uleb(&p, end);
                if (code && code < dx->len && dx->ncode < DEX_MAX_METHODS) {
                    dx->code[dx->ncode].method_idx = midx;
                    dx->code[dx->ncode].code_off = code;
                    dx->ncode++;
                }
            }
            midx = 0;
            for (uint32_t k = 0; k < vm && p < end; k++) {
                midx += uleb(&p, end);
                uleb(&p, end);
                uint32_t code = uleb(&p, end);
                if (code && code < dx->len && dx->ncode < DEX_MAX_METHODS) {
                    dx->code[dx->ncode].method_idx = midx;
                    dx->code[dx->ncode].code_off = code;
                    dx->ncode++;
                }
            }
        }
    }
}

static uint32_t dx_find_code(dex_t *dx, uint32_t midx) {
    for (int i = 0; i < dx->ncode; i++)
        if (dx->code[i].method_idx == midx) return dx->code[i].code_off;
    return 0;
}

static void print_value(dex_t *dx, uint64_t v) {
    if ((v & TAG_MASK) == TAG_STR) {
        const char *s = dx_string(dx, (uint32_t)(v & 0xFFFFFFFFu));
        if (s) stream_write(dx->out, s, strlen(s));
    } else {
        stream_printf(dx->out, "%ld", (long)dx_int(v));
    }
}

static int dex_call(dex_t *dx, uint32_t midx, uint64_t *args, int nargs,
                    uint64_t *ret, int depth);

static int do_invoke(dex_t *dx, uint32_t midx, int *reglist, int count,
                     uint64_t *regs, uint64_t *result, int depth) {
    if (depth >= DEX_MAX_DEPTH) return dx_fail(dx, "android: call stack too deep");
    if (midx >= dx->nmeth) return dx_fail(dx, "android: bad method index");

    const uint8_t *m = dx->d + dx->methoff + (size_t)midx * 8;
    uint32_t class_idx = rd16(m + 0);
    uint32_t proto_idx = rd16(m + 2);
    uint32_t name_idx = rd32(m + 4);
    (void)proto_idx;

    const char *name = dx_string(dx, name_idx);
    const char *cls = dx_type(dx, class_idx);
    if (!name) return dx_fail(dx, "android: bad method name");

    uint64_t argv[DEX_MAX_REGS];
    if (count > DEX_MAX_REGS) count = DEX_MAX_REGS;
    for (int i = 0; i < count; i++) {
        if (reglist[i] < 0 || reglist[i] >= DEX_MAX_REGS)
            return dx_fail(dx, "android: register out of range");
        argv[i] = regs[reglist[i]];
    }

    if (!strcmp(name, "println") || !strcmp(name, "print")) {
        if (count >= 2) print_value(dx, argv[1]);
        if (!strcmp(name, "println")) stream_write(dx->out, "\n", 1);
        *result = 0;
        return 0;
    }
    if (!strcmp(name, "append") || !strcmp(name, "toString"))
        return dx_fail(dx, "android: StringBuilder is not implemented yet");

    uint32_t code = dx_find_code(dx, midx);
    if (!code) {
        ksnprintf(dx->err, sizeof dx->err, "android: no implementation for %s->%s%s",
                  cls ? cls : "?", name, "");
        return -1;
    }
    return dex_call(dx, midx, argv, count, result, depth + 1);
}

static int dex_call(dex_t *dx, uint32_t midx, uint64_t *args, int nargs,
                    uint64_t *ret, int depth) {
    *ret = 0;
    uint32_t code = dx_find_code(dx, midx);
    if (!code) {
        ksnprintf(dx->err, sizeof dx->err, "android: method %u has no code", midx);
        return -1;
    }
    if ((size_t)code + 16 > dx->len) return dx_fail(dx, "android: truncated code item");
    const uint8_t *c = dx->d + code;
    uint32_t regs_size = rd16(c + 0);
    uint32_t ins_size = rd16(c + 2);
    uint32_t insns_size = rd32(c + 12);
    const uint8_t *insns = c + 16;

    if (regs_size == 0 || regs_size > DEX_MAX_REGS)
        return dx_fail(dx, "android: register file too large");
    if ((size_t)code + 16 + (size_t)insns_size * 2 > dx->len)
        return dx_fail(dx, "android: code runs past the dex");

    uint64_t regs[DEX_MAX_REGS];
    memset(regs, 0, sizeof regs);
    uint32_t base = regs_size > ins_size ? regs_size - ins_size : 0;
    for (int i = 0; i < nargs && base + (uint32_t)i < regs_size; i++)
        regs[base + i] = args[i];

    uint64_t result = 0;
    uint32_t steps = 0;
    uint32_t pc = 0;

#define U(i) ((size_t)(i) < (size_t)insns_size ? rd16(insns + (size_t)(i) * 2) : 0)

    while (pc < insns_size) {
        if (++steps > DEX_STEP_LIMIT) return dx_fail(dx, "android: instruction budget exhausted");
        uint16_t u = U(pc);
        uint8_t op = (uint8_t)(u & 0xFF);
        uint32_t a8 = (u >> 8) & 0xFF;
        uint32_t a4 = (u >> 8) & 0xF;
        uint32_t b4 = (u >> 12) & 0xF;
        int32_t s16 = (int16_t)U(pc + 1);

        switch (op) {
        case 0x00:                       /* nop */
            pc += 1; break;
        case 0x01: case 0x04: case 0x07: /* move vA, vB */
            if (a4 < regs_size && b4 < regs_size) regs[a4] = regs[b4];
            pc += 1; break;
        case 0x02: case 0x05: case 0x08: /* move/from16 vAA, vBBBB */
            if (a8 < regs_size && U(pc + 1) < regs_size) regs[a8] = regs[U(pc + 1)];
            pc += 2; break;
        case 0x03: case 0x06: case 0x09: /* move/16 vAAAA, vBBBB */
            if (U(pc + 1) < regs_size && U(pc + 2) < regs_size) regs[U(pc + 1)] = regs[U(pc + 2)];
            pc += 3; break;
        case 0x0A: case 0x0B: case 0x0C: /* move-result* vAA */
            if (a8 < regs_size) regs[a8] = result;
            pc += 1; break;
        case 0x0E:                       /* return-void */
            return 0;
        case 0x0F: case 0x10: case 0x11: /* return vAA */
            *ret = a8 < regs_size ? regs[a8] : 0;
            return 0;
        case 0x12: {                     /* const/4 vA, #+B */
            int32_t v = (int32_t)(u >> 12);
            if (v & 8) v |= ~0xF;
            if (a4 < regs_size) regs[a4] = (uint64_t)(int64_t)v;
            pc += 1; break;
        }
        case 0x13:                       /* const/16 vAA, #+BBBB */
            if (a8 < regs_size) regs[a8] = (uint64_t)(int64_t)s16;
            pc += 2; break;
        case 0x14: {                     /* const vAA, #+BBBBBBBB */
            int32_t v = (int32_t)(U(pc + 1) | ((uint32_t)U(pc + 2) << 16));
            if (a8 < regs_size) regs[a8] = (uint64_t)(int64_t)v;
            pc += 3; break;
        }
        case 0x15: {                     /* const/high16 vAA, #+BBBB0000 */
            int32_t v = (int32_t)((uint32_t)s16 << 16);
            if (a8 < regs_size) regs[a8] = (uint64_t)(int64_t)v;
            pc += 2; break;
        }
        case 0x1A:                       /* const-string vAA, string@BBBB */
        case 0x1B: {                     /* const-string/jumbo vAA, string@BBBBBBBB */
            uint32_t idx = op == 0x1A ? U(pc + 1)
                                      : (U(pc + 1) | ((uint32_t)U(pc + 2) << 16));
            if (a8 < regs_size) regs[a8] = TAG_STR | (uint64_t)idx;
            pc += op == 0x1A ? 2 : 3; break;
        }
        case 0x1F:                       /* check-cast */
            pc += 2; break;
        case 0x1D: case 0x1E:            /* monitor-enter / monitor-exit */
            pc += 1; break;
        case 0x28: {                     /* goto +AA */
            int32_t off = (int8_t)(u >> 8);
            pc = (uint32_t)((int32_t)pc + off); break;
        }
        case 0x29: {                     /* goto/16 +AAAA */
            pc = (uint32_t)((int32_t)pc + s16); break;
        }
        case 0x2A: {                     /* goto/32 +AAAAAAAA */
            int32_t off = (int32_t)(U(pc + 1) | ((uint32_t)U(pc + 2) << 16));
            pc = (uint32_t)((int32_t)pc + off); break;
        }
        case 0x32: case 0x33: case 0x34: case 0x35: case 0x36: case 0x37: {
            uint32_t x = a4 < regs_size ? (uint32_t)dx_int(regs[a4]) : 0;
            uint32_t y = b4 < regs_size ? (uint32_t)dx_int(regs[b4]) : 0;
            bool take = false;
            if (op == 0x32) take = (int32_t)x == (int32_t)y;
            else if (op == 0x33) take = (int32_t)x != (int32_t)y;
            else if (op == 0x34) take = (int32_t)x < (int32_t)y;
            else if (op == 0x35) take = (int32_t)x >= (int32_t)y;
            else if (op == 0x36) take = (int32_t)x > (int32_t)y;
            else take = (int32_t)x <= (int32_t)y;
            if (take) pc = (uint32_t)((int32_t)pc + s16);
            else pc += 2;
            break;
        }
        case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x3C: case 0x3D: {
            int32_t x = a8 < regs_size ? (int32_t)dx_int(regs[a8]) : 0;
            bool take = false;
            if (op == 0x38) take = x == 0;
            else if (op == 0x39) take = x != 0;
            else if (op == 0x3A) take = x < 0;
            else if (op == 0x3B) take = x >= 0;
            else if (op == 0x3C) take = x > 0;
            else take = x <= 0;
            if (take) pc = (uint32_t)((int32_t)pc + s16);
            else pc += 2;
            break;
        }
        case 0x60: case 0x62: {          /* sget / sget-object vAA, field@BBBB */
            uint32_t fidx = U(pc + 1);
            if (a8 >= regs_size) return dx_fail(dx, "android: field register out of range");
            if (fidx >= dx->nfield) return dx_fail(dx, "android: bad field index");
            const uint8_t *f = dx->d + dx->fieldoff + (size_t)fidx * 8;
            const char *fname = dx_string(dx, rd32(f + 4));
            const char *tname = dx_type(dx, rd16(f + 2));
            if (fname && !strcmp(fname, "out") && tname && strstr(tname, "PrintStream"))
                regs[a8] = TAG_OUT;
            else if (fname && (!strcmp(fname, "err") || !strcmp(fname, "in")))
                regs[a8] = TAG_OUT;
            else
                regs[a8] = 0;
            pc += 2; break;
        }
        case 0x6E: case 0x6F: case 0x70: case 0x71: case 0x72: { /* invoke-kind */
            int count = (int)((u >> 12) & 0xF);
            if (count > 5) return dx_fail(dx, "android: invoke count out of range");
            int g = (int)((u >> 8) & 0xF);
            uint32_t midx = U(pc + 1);
            uint16_t r = U(pc + 2);
            int reglist[5];
            reglist[0] = r & 0xF;
            reglist[1] = (r >> 4) & 0xF;
            reglist[2] = (r >> 8) & 0xF;
            reglist[3] = (r >> 12) & 0xF;
            reglist[4] = g;
            if (do_invoke(dx, midx, reglist, count, regs, &result, depth) < 0) return -1;
            pc += 3; break;
        }
        case 0x74: case 0x75: case 0x76: case 0x77: case 0x78: { /* /range */
            int count = (int)((u >> 8) & 0xFF);
            uint32_t midx = U(pc + 1);
            int first = (int)U(pc + 2);
            int reglist[DEX_MAX_REGS];
            if (count > DEX_MAX_REGS || first + count > DEX_MAX_REGS)
                return dx_fail(dx, "android: invoke/range out of bounds");
            for (int i = 0; i < count; i++) reglist[i] = first + i;
            if (do_invoke(dx, midx, reglist, count, regs, &result, depth) < 0) return -1;
            pc += 3; break;
        }
        case 0x90: case 0x91: case 0x92: case 0x93: case 0x94:
        case 0x95: case 0x96: case 0x97: case 0x98: case 0x99: case 0x9A: {
            uint32_t bb = U(pc + 1) & 0xFF, cc = (U(pc + 1) >> 8) & 0xFF;
            if (a8 >= regs_size || bb >= regs_size || cc >= regs_size)
                return dx_fail(dx, "android: arithmetic register out of range");
            int32_t x = (int32_t)dx_int(regs[bb]), y = (int32_t)dx_int(regs[cc]);
            int32_t v = 0;
            switch (op) {
            case 0x90: v = (int32_t)((uint32_t)x + (uint32_t)y); break;
            case 0x91: v = (int32_t)((uint32_t)x - (uint32_t)y); break;
            case 0x92: v = (int32_t)((uint32_t)x * (uint32_t)y); break;
            case 0x93: v = y ? x / y : 0; break;
            case 0x94: v = y ? x % y : 0; break;
            case 0x95: v = x & y; break;
            case 0x96: v = x | y; break;
            case 0x97: v = x ^ y; break;
            case 0x98: v = (int32_t)((uint32_t)x << (y & 31)); break;
            case 0x99: v = x >> (y & 31); break;
            default:   v = (int32_t)((uint32_t)x >> (y & 31)); break;
            }
            regs[a8] = (uint64_t)(int64_t)v;
            pc += 2; break;
        }
        case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4:
        case 0xB5: case 0xB6: case 0xB7: case 0xB8: case 0xB9: case 0xBA: {
            if (a4 >= regs_size || b4 >= regs_size)
                return dx_fail(dx, "android: arithmetic register out of range");
            int32_t x = (int32_t)dx_int(regs[a4]), y = (int32_t)dx_int(regs[b4]);
            int32_t v = 0;
            switch (op) {
            case 0xB0: v = (int32_t)((uint32_t)x + (uint32_t)y); break;
            case 0xB1: v = (int32_t)((uint32_t)x - (uint32_t)y); break;
            case 0xB2: v = (int32_t)((uint32_t)x * (uint32_t)y); break;
            case 0xB3: v = y ? x / y : 0; break;
            case 0xB4: v = y ? x % y : 0; break;
            case 0xB5: v = x & y; break;
            case 0xB6: v = x | y; break;
            case 0xB7: v = x ^ y; break;
            case 0xB8: v = (int32_t)((uint32_t)x << (y & 31)); break;
            case 0xB9: v = x >> (y & 31); break;
            default:   v = (int32_t)((uint32_t)x >> (y & 31)); break;
            }
            regs[a4] = (uint64_t)(int64_t)v;
            pc += 1; break;
        }
        case 0xD0: case 0xD1: case 0xD2: case 0xD3: case 0xD4:
        case 0xD5: case 0xD6: case 0xD7: {  /* /lit16 */
            uint32_t bb = U(pc + 1) & 0xFF;
            int32_t lit = (int16_t)U(pc + 1);
            if (a8 >= regs_size || bb >= regs_size)
                return dx_fail(dx, "android: literal register out of range");
            int32_t x = (int32_t)dx_int(regs[bb]);
            int32_t v = 0;
            switch (op) {
            case 0xD0: v = (int32_t)((uint32_t)x + (uint32_t)lit); break;
            case 0xD1: v = lit - x; break;
            case 0xD2: v = (int32_t)((uint32_t)x * (uint32_t)lit); break;
            case 0xD3: v = lit ? x / lit : 0; break;
            case 0xD4: v = lit ? x % lit : 0; break;
            case 0xD5: v = x & lit; break;
            case 0xD6: v = x | lit; break;
            default:   v = x ^ lit; break;
            }
            regs[a8] = (uint64_t)(int64_t)v;
            pc += 2; break;
        }
        case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC:
        case 0xDD: case 0xDE: case 0xDF: case 0xE0: case 0xE1: case 0xE2: { /* /lit8 */
            uint32_t bb = (U(pc + 1) >> 8) & 0xFF;
            int32_t lit = (int8_t)(U(pc + 1) & 0xFF);
            if (a8 >= regs_size || bb >= regs_size)
                return dx_fail(dx, "android: literal register out of range");
            int32_t x = (int32_t)dx_int(regs[bb]);
            int32_t v = 0;
            switch (op) {
            case 0xD8: v = (int32_t)((uint32_t)x + (uint32_t)lit); break;
            case 0xD9: v = lit - x; break;
            case 0xDA: v = (int32_t)((uint32_t)x * (uint32_t)lit); break;
            case 0xDB: v = lit ? x / lit : 0; break;
            case 0xDC: v = lit ? x % lit : 0; break;
            case 0xDD: v = x & lit; break;
            case 0xDE: v = x | lit; break;
            case 0xDF: v = x ^ lit; break;
            case 0xE0: v = (int32_t)((uint32_t)x << (lit & 31)); break;
            case 0xE1: v = x >> (lit & 31); break;
            default:   v = (int32_t)((uint32_t)x >> (lit & 31)); break;
            }
            regs[a8] = (uint64_t)(int64_t)v;
            pc += 2; break;
        }
        default:
            ksnprintf(dx->err, sizeof dx->err,
                      "android: unsupported Dalvik opcode 0x%02x at pc %u", op, pc);
            return -1;
        }
    }
#undef U
    return 0;
}

/* ----------------------------------------------------------- APK container */

static const uint8_t *find_classes_dex(const uint8_t *d, size_t len, size_t *out_len,
                                       char *err, size_t errlen) {
    if (len >= 8 && !memcmp(d, "dex\n", 4)) {
        *out_len = len;
        return d;
    }
    size_t off = 0;
    while (off + 30 <= len && rd32(d + off) == 0x04034B50u) {
        uint16_t method = rd16(d + off + 8);
        uint32_t csize = rd32(d + off + 18);
        uint16_t nlen = rd16(d + off + 26);
        uint16_t elen = rd16(d + off + 28);
        if (off + 30 + nlen + elen > len) break;
        const char *name = (const char *)(d + off + 30);
        if (nlen == 11 && !memcmp(name, "classes.dex", 11)) {
            size_t data_off = off + 30 + nlen + elen;
            if (method != 0) {
                ksnprintf(err, errlen, "APK classes.dex uses compression method %u; "
                          "only stored entries are supported", method);
                return NULL;
            }
            if (data_off + csize > len) {
                ksnprintf(err, errlen, "APK classes.dex is truncated");
                return NULL;
            }
            *out_len = csize;
            return d + data_off;
        }
        off = off + 30 + nlen + elen + csize;
    }
    ksnprintf(err, errlen, "archive has no classes.dex (not an Android package)");
    return NULL;
}

/* ------------------------------------------------------------------ entry */

int android_run(fs_node *file, proc_t *p, char *err, size_t errlen) {
    size_t len = 0;
    const uint8_t *d = find_classes_dex(file->data, file->size, &len, err, errlen);
    if (!d) return -ENOEXEC_UNKNOWN;

    if (len < 0x70 || memcmp(d, "dex\n", 4) || d[7] != 0) {
        ksnprintf(err, errlen, "not a DEX file (bad magic)");
        return -ENOEXEC_UNKNOWN;
    }
    if (rd32(d + 36) != 0x70 || rd32(d + 40) != 0x12345678u) {
        ksnprintf(err, errlen, "unsupported DEX header (version or endianness)");
        return -ENOEXEC_UNKNOWN;
    }
    uint32_t file_size = rd32(d + 32);
    if (file_size > len) {
        ksnprintf(err, errlen, "DEX declares %u bytes but only %lu are present",
                  file_size, (unsigned long)len);
        return -ENOEXEC_UNKNOWN;
    }

    dex_t dx;
    memset(&dx, 0, sizeof dx);
    dx.d = d;
    dx.len = file_size;
    dx.nstr = rd32(d + 56);  dx.stroff = rd32(d + 60);
    dx.ntype = rd32(d + 64); dx.typeoff = rd32(d + 68);
    dx.nproto = rd32(d + 72); dx.protooff = rd32(d + 76);
    dx.nfield = rd32(d + 80); dx.fieldoff = rd32(d + 84);
    dx.nmeth = rd32(d + 88); dx.methoff = rd32(d + 92);
    dx.nclass = rd32(d + 96); dx.classoff = rd32(d + 100);
    dx.out = p->out ? p->out : stream_console();

    if (dx.nstr > 100000 || dx.ntype > 100000 || dx.nmeth > 100000 ||
        (size_t)dx.stroff + (size_t)dx.nstr * 4 > dx.len ||
        (size_t)dx.typeoff + (size_t)dx.ntype * 4 > dx.len ||
        (size_t)dx.methoff + (size_t)dx.nmeth * 8 > dx.len ||
        (size_t)dx.fieldoff + (size_t)dx.nfield * 8 > dx.len ||
        (size_t)dx.classoff + (size_t)dx.nclass * 32 > dx.len) {
        ksnprintf(err, errlen, "DEX tables run past the end of the file");
        return -ENOEXEC_UNKNOWN;
    }

    dx_build_code(&dx);

    uint32_t main_idx = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < dx.nmeth; i++) {
        const uint8_t *m = d + dx.methoff + (size_t)i * 8;
        const char *name = dx_string(&dx, rd32(m + 4));
        if (name && !strcmp(name, "main") && dx_find_code(&dx, i)) {
            main_idx = i;
            break;
        }
    }
    if (main_idx == 0xFFFFFFFFu) {
        ksnprintf(err, errlen, "DEX has no main() method with a body");
        return -ENOEXEC_UNKNOWN;
    }

    stream_printf(dx.out, "  \033[35mandroid\033[0m dex 035: %u strings, %u methods, %u class%s\n",
                  dx.nstr, dx.nmeth, dx.nclass, dx.nclass == 1 ? "" : "es");
    uint64_t ret = 0;
    if (dex_call(&dx, main_idx, NULL, 0, &ret, 0) < 0) {
        ksnprintf(err, errlen, "%s", dx.err[0] ? dx.err : "android: bytecode fault");
        return -ENOEXEC_UNKNOWN;
    }

    p->persona = PERSONA_ANDROID;
    p->entry = 1;
    p->completed = true;
    p->exit_code = (int)(int32_t)(uint32_t)ret;
    return 0;
}
