/* Spiral - installed application registry
 *
 * An app is a directory under /apps with an app.conf manifest:
 *
 *   name=Hello
 *   exec=hello.exe          (relative to the app directory, or absolute)
 *   platform=PE32+          (what the compatibility layer called it)
 *   runner=windows-pe
 *   runnable=1
 *   note=64-bit x86_64 console executable
 *
 * The desktop launcher and the `app` shell builtin read the same registry, and
 * every launch goes through the same persona loaders as `run`.
 */
#ifndef SPIRAL_APPS_H
#define SPIRAL_APPS_H

#include "kernel.h"
#include "fs.h"

#define APPS_MAX 32

typedef struct {
    char slug[32];
    char name[48];
    char exec[128];
    char platform[32];
    char runner[28];
    char category[20];
    char note[120];
    bool runnable;
    bool present;
} app_entry_t;

void     apps_init(void);
int      apps_count(void);
const app_entry_t *apps_at(int i);
const app_entry_t *apps_find(const char *slug);
int      apps_install(const char *path, stream_t *out, stream_t *err);
int      apps_remove(const char *slug, stream_t *out, stream_t *err);
int      apps_run(const char *slug, int argc, char **argv, stream_t *in,
                  stream_t *out, stream_t *err);
void     apps_status(stream_t *out);
int      apps_selftest(stream_t *out);

#endif /* SPIRAL_APPS_H */
