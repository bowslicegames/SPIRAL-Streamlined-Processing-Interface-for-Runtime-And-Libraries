/* Spiral - foreign binary identification */
#ifndef SPIRAL_COMPAT_H
#define SPIRAL_COMPAT_H

#include "kernel.h"
#include "fs.h"
#include "proc.h"

typedef enum {
    FMT_UNKNOWN = 0,
    FMT_ELF,
    FMT_PE,
    FMT_MACHO,
    FMT_DEX,
    FMT_APK,
    FMT_TPK,
    FMT_DEB,
    FMT_RPM,
    FMT_TAR,
    FMT_ZIP,
    FMT_SCRIPT,
    FMT_GZIP,
    FMT_ISO,
    FMT_FAT,
} format_t;

typedef struct {
    format_t    format;
    const char *name;
    const char *platform;
    const char *runner;
    bool        runnable;
    char        detail[192];
} ident_t;

void        identify_buf(const uint8_t *data, size_t len, ident_t *out);
void        identify_file(fs_node *f, ident_t *out);
const char *format_label(format_t f);
const char *persona_name(persona_t p);
void        compat_matrix(stream_t *out);

#endif
