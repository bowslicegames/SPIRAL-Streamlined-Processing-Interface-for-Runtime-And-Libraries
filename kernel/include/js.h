/* Spiral - JavaScript engine (ES5 subset)
 *
 * A self-contained interpreter for page scripts: no libc, no floating point
 * hardware (the kernel is built with -mgeneral-regs-only), no compiler in the
 * image.  Numbers are a decimal float (int64 mantissa x 10^exponent), so
 * 0.1 + 0.2 is exactly 0.3 and integer output has no ".0"; the trade-off is
 * 18 significant digits instead of IEEE-754's exact binary semantics, and
 * bitwise operators are not implemented.
 *
 * Supported: var/let/const, functions and closures, recursion, objects and
 * arrays, `this`, if/else, while, do/while, for, for-in, break/continue,
 * return, throw, try/catch/finally, typeof, delete, the conditional and
 * assignment operators (including compound and ++/--), string/number/bool
 * coercion, Array/String/Object/Math/JSON/console/parseInt/parseFloat/isNaN,
 * Function.call/apply and JSON round trips.
 *
 * Not supported, and reported as a parse or runtime error rather than
 * silently mis-executed: prototypes and instanceof, regex literals,
 * getters/setters, generators/async, ES6 classes, arrows, template strings,
 * destructuring, spread, bitwise operators and typed arrays.
 *
 * Every evaluation uses its own arena, so objects, strings and closures are
 * released when the script ends.  A step counter (200k) and a recursion
 * depth limit keep a runaway script from wedging the kernel.
 */
#ifndef SPIRAL_JS_H
#define SPIRAL_JS_H

#include "kernel.h"
#include "fs.h"

/* Evaluate a script.  `out` receives the value of the last expression
 * statement (like a console) and anything console.log() prints.  On a parse
 * or runtime error a message with the line number is written to `err` and a
 * negative value is returned; the interpreter never longjmps or panics. */
int  js_eval(const char *src, stream_t *out, char *err, size_t errcap);

/* The shell's entry point; identical to js_eval today. */
int  js_run(const char *src, stream_t *out, char *err, size_t errcap);

/* Language and standard-library vectors, run by the kernel self-test. */
bool js_selftest(void);

#endif /* SPIRAL_JS_H */
