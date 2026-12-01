/* Spiral - binary format identification and personality table */
#include "compat.h"

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

static bool has_at(const uint8_t *data, size_t len, size_t off, const char *needle) {
    size_t n = strlen(needle);
    return off + n <= len && !memcmp(data + off, needle, n);
}

static bool contains(const uint8_t *data, size_t len, const char *needle) {
    size_t n = strlen(needle);
    if (!n || n > len) return false;
    for (size_t i = 0; i + n <= len; i++)
        if (!memcmp(data + i, needle, n)) return true;
    return false;
}

const char *format_label(format_t f) {
    switch (f) {
    case FMT_ELF: return "ELF";
    case FMT_PE: return "PE";
    case FMT_MACHO: return "Mach-O";
    case FMT_DEX: return "DEX";
    case FMT_APK: return "APK";
    case FMT_TPK: return "TPK";
    case FMT_DEB: return "deb";
    case FMT_RPM: return "rpm";
    case FMT_TAR: return "tar";
    case FMT_ZIP: return "zip";
    case FMT_SCRIPT: return "script";
    case FMT_GZIP: return "gzip";
    case FMT_ISO: return "iso9660";
    case FMT_FAT: return "fat";
    default: return "unknown";
    }
}

const char *persona_name(persona_t p) {
    switch (p) {
    case PERSONA_LINUX: return "linux";
    case PERSONA_DARWIN: return "darwin";
    case PERSONA_WINDOWS: return "windows";
    case PERSONA_ANDROID: return "android";
    default: return "?";
    }
}

void identify_buf(const uint8_t *d, size_t len, ident_t *out) {
    memset(out, 0, sizeof *out);
    out->format = FMT_UNKNOWN;
    out->name = "unknown";
    out->platform = "unrecognised";
    out->runner = "none";
    out->runnable = false;
    strcpy(out->detail, "no known executable or container signature");

    if (!d || len < 4) return;

    if (d[0] == 0x7F && d[1] == 'E' && d[2] == 'L' && d[3] == 'F') {
        int cls = d[4];
        int data_enc = d[5];
        uint16_t type = len > 18 ? rd16(d + 16) : 0;
        uint16_t machine = len > 20 ? rd16(d + 18) : 0;
        const char *mach = machine == 0x3E ? "x86_64" : machine == 0xB7 ? "aarch64" :
                           machine == 0x28 ? "arm" : machine == 0x03 ? "i386" : "other";
        bool dynamic = false;
        if (cls == 2 && len > 64) {
            uint64_t phoff = rd64(d + 32);
            uint16_t phentsize = rd16(d + 54), phnum = rd16(d + 56);
            for (uint16_t i = 0; i < phnum; i++) {
                uint64_t o = phoff + (uint64_t)i * phentsize;
                if (o + 4 > len) break;
                if (rd32(d + o) == 3) dynamic = true;
            }
        }
        out->format = FMT_ELF;
        out->name = cls == 2 ? (data_enc == 1 ? "ELF64" : "ELF64-BE") : "ELF32";
        out->platform = machine == 0x3E ? "Linux / Android / BSD (x86_64)" : "Linux / Android / BSD";
        out->runner = "linux-elf";
        out->runnable = (cls == 2 && data_enc == 1 && machine == 0x3E && type == 2 && !dynamic);
        ksnprintf(out->detail, sizeof out->detail, "%s %s %s%s",
                  cls == 2 ? "64-bit" : "32-bit", mach,
                  type == 2 ? "executable" : type == 3 ? "PIE executable" : "object/shared",
                  dynamic ? ", dynamically linked (needs an ELF interpreter)" : ", statically linked");
        return;
    }

    if (d[0] == 'M' && d[1] == 'Z' && len > 0x40) {
        uint32_t lfanew = rd32(d + 0x3C);
        if (lfanew + 24 <= len && has_at(d, len, lfanew, "PE\0\0")) {
            uint16_t machine = rd16(d + lfanew + 4);
            uint16_t nsec = rd16(d + lfanew + 6);
            uint16_t opt_magic = rd16(d + lfanew + 24);
            uint16_t subsystem = lfanew + 24 + 68 + 2 <= len ? rd16(d + lfanew + 24 + 68) : 0;
            bool dotnet = false;
            if (opt_magic == 0x20B) {
                size_t dirs = (size_t)lfanew + 24 + 112;
                if (dirs + 15 * 8 <= len)
                    dotnet = rd32(d + dirs + 14 * 8) != 0;
            }
            out->format = FMT_PE;
            out->name = opt_magic == 0x20B ? "PE32+" : "PE32";
            out->platform = machine == 0x8664 ? "Windows (x86_64)" :
                            machine == 0x14C ? "Windows (i386)" :
                            machine == 0xAA64 ? "Windows (arm64)" : "Windows";
            out->runner = "windows-pe";
            out->runnable = (opt_magic == 0x20B && machine == 0x8664 && !dotnet);
            ksnprintf(out->detail, sizeof out->detail,
                      "%s, %u sections, %s subsystem%s",
                      opt_magic == 0x20B ? "PE32+ 64-bit" : "PE32",
                      nsec, subsystem == 3 ? "console" : subsystem == 2 ? "GUI" : "other",
                      dotnet ? ", .NET assembly (needs a CLR)" : "");
            return;
        }
    }

    if (len > 16 && (rd32(d) == 0xFEEDFACF || rd32(d) == 0xFEEDFACE)) {
        uint32_t cputype = rd32(d + 4);
        if (cputype == 0x01000007) cputype = 0x01000007;
        out->format = FMT_MACHO;
        out->name = rd32(d) == 0xFEEDFACF ? "Mach-O 64" : "Mach-O 32";
        out->platform = "macOS / iOS";
        out->runner = "darwin-macho";
        out->runnable = (rd32(d) == 0xFEEDFACF && rd32(d + 4) == 0x01000007);
        ksnprintf(out->detail, sizeof out->detail, "%s, %s executable",
                  rd32(d + 4) == 0x01000007 ? "x86_64" :
                  rd32(d + 4) == 0x0100000C ? "arm64" : "unknown cpu",
                  rd32(d + 12) == 2 ? "MH_EXECUTE" : "non-executable image");
        return;
    }

    if (rd32(d) == 0xCAFEBABE) {
        out->format = FMT_MACHO;
        out->name = "Mach-O universal";
        out->platform = "macOS / iOS";
        out->runner = "darwin-macho";
        out->runnable = false;
        strcpy(out->detail, "fat/universal binary: architecture slice selection required");
        return;
    }

    if (len > 8 && !memcmp(d, "dex\n", 4)) {
        uint32_t file_size = len > 0x24 ? rd32(d + 0x20) : 0;
        uint32_t string_ids = len > 0x38 ? rd32(d + 0x38) : 0;
        uint32_t class_defs = len > 0x60 ? rd32(d + 0x60) : 0;
        out->format = FMT_DEX;
        out->name = "DEX";
        out->platform = "Android / ART";
        out->runner = "android-dex";
        out->runnable = file_size >= 0x70 && file_size <= len;
        ksnprintf(out->detail, sizeof out->detail,
                  "Dalvik bytecode v%d, %u strings, %u classes, %u bytes",
                  d[6] - '0', string_ids, class_defs, file_size);
        return;
    }

    if (d[0] == 'P' && d[1] == 'K' && d[2] == 3 && d[3] == 4) {
        bool apk = contains(d, len, "classes.dex");
        bool manifest = contains(d, len, "AndroidManifest.xml");
        bool tizen = contains(d, len, "tizen-manifest.xml");
        out->format = tizen ? FMT_TPK : apk ? FMT_APK : FMT_ZIP;
        out->name = tizen ? "Tizen TPK/WGT" : apk ? "Android APK" : "ZIP";
        out->platform = tizen ? "Samsung Tizen" : apk ? "Android" : "container";
        out->runner = tizen ? "tizen-container" : apk ? "android-dex" : "none";
        out->runnable = apk && manifest;
        ksnprintf(out->detail, sizeof out->detail, "%s%s%s",
                  apk ? "Android package with classes.dex" : "ZIP container",
                  manifest ? ", AndroidManifest.xml present" : "",
                  tizen ? ", Tizen manifest present" : "");
        return;
    }

    if (has_at(d, len, 0, "!<arch>\n") && contains(d, len < 1024 ? len : 1024, "debian-binary")) {
        out->format = FMT_DEB;
        out->name = "Debian package";
        out->platform = "Debian / Ubuntu / Mint / Pop!_OS ...";
        out->runner = "package";
        strcpy(out->detail, "ar archive: control.tar, data.tar, debian-binary");
        return;
    }

    if (rd32(d) == 0xEDABEEDB) {
        out->format = FMT_RPM;
        out->name = "RPM package";
        out->platform = "Fedora / RHEL / openSUSE / Mageia ...";
        out->runner = "package";
        strcpy(out->detail, "RPM lead + header + cpio payload");
        return;
    }

    if (len > 262 && !memcmp(d + 257, "ustar", 5)) {
        out->format = FMT_TAR;
        out->name = "tar archive";
        out->platform = "Unix";
        out->runner = "archive";
        strcpy(out->detail, "POSIX ustar archive");
        return;
    }

    if (d[0] == '#' && d[1] == '!') {
        size_t n = 0;
        while (n < len && n < 120 && d[n] != '\n') n++;
        out->format = FMT_SCRIPT;
        out->name = "script";
        out->platform = "Unix";
        out->runner = "none";
        ksnprintf(out->detail, sizeof out->detail, "interpreter: %.*s", (int)n, (const char *)d);
        return;
    }

    if (d[0] == 0x1F && d[1] == 0x8B) {
        out->format = FMT_GZIP;
        out->name = "gzip";
        out->platform = "any";
        out->runner = "none";
        strcpy(out->detail, "deflate stream (inflate not implemented)");
        return;
    }

    if (len > 0x8001 && !memcmp(d + 0x8001, "CD001", 5)) {
        out->format = FMT_ISO;
        out->name = "ISO 9660";
        out->platform = "any";
        out->runner = "none";
        strcpy(out->detail, "optical disc image");
        return;
    }

    if (len > 0x36 && !memcmp(d + 0x36, "FAT", 3)) {
        out->format = FMT_FAT;
        out->name = "FAT";
        out->platform = "any";
        out->runner = "none";
        strcpy(out->detail, "DOS/Windows filesystem image");
        return;
    }
}

void identify_file(fs_node *f, ident_t *out) {
    if (!f || f->type != FS_FILE) {
        memset(out, 0, sizeof *out);
        out->format = FMT_UNKNOWN;
        out->name = "not a file";
        out->platform = "-";
        out->runner = "none";
        return;
    }
    identify_buf(f->data, f->size, out);
}

void compat_matrix(stream_t *out) {
    stream_printf(out,
        "\n  \033[1mSPIRAL COMPATIBILITY LAYER\033[0m\n"
        "  ---------------------------------------------------------------------------\n"
        "  platform            format          runner           status\n"
        "  ---------------------------------------------------------------------------\n"
        "  Linux               ELF64 x86_64    linux-elf        native ring-3, syscall ABI\n"
        "  Android             APK / DEX       android-dex      Dalvik VM subset\n"
        "  Windows             PE32+ x86_64    windows-pe       Win32 API subset, ring-3\n"
        "  macOS / iOS         Mach-O 64       darwin-macho     BSD syscall subset\n"
        "  Samsung (Tizen)     TPK / WGT       tizen-container  package inspection\n"
        "  Debian/Ubuntu       .deb            package          ar archive inspection\n"
        "  Fedora/RHEL/SUSE    .rpm            package          header inspection\n"
        "  ---------------------------------------------------------------------------\n"
        "  All foreign code runs with U/S pages in ring 3; kernel pages are never\n"
        "  mapped user-accessible, and every process gets a fresh address space.\n"
        "\n");
}
