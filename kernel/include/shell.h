/* Spiral - conch shell */
#ifndef SPIRAL_SHELL_H
#define SPIRAL_SHELL_H

#include "kernel.h"
#include "fs.h"

void     shell_init(void);
void     shell_run(void) __attribute__((noreturn));
int      shell_exec_line(const char *line, stream_t *in, stream_t *out, stream_t *err);
fs_node *shell_cwd(void);
void     shell_set_cwd(fs_node *node);
int      shell_last_status(void);
int      selftest_run(bool verbose);

/* used by the desktop terminal: prompt rendering and shared history */
void        shell_prompt(char *buf, size_t cap);
void        shell_history_add(const char *line);
int         shell_history_count(void);
const char *shell_history_line(int i);

#endif
