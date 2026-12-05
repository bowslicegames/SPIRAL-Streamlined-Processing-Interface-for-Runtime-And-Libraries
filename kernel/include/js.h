/* Spiral - JavaScript engine (ES5 subset) */
#ifndef SPIRAL_JS_H
#define SPIRAL_JS_H

#include "kernel.h"
#include "fs.h"

/* Evaluate a script.  `out` receives the value of the last expression
 * statement (like a console); `err` is filled on a parse or runtime error. */
int  js_eval(const char *src, stream_t *out, char *err, size_t errcap);

/* Run a script that writes to the kernel console, for the shell. */
int  js_run(const char *src, stream_t *out, char *err, size_t errcap);

/* Parse + execute vectors: literals, arithmetic, strings, arrays, objects,
 * functions/closures, loops, exceptions, and a small standard library. */
bool js_selftest(void);

#endif /* SPIRAL_JS_H */
