/* Spiral - JavaScript engine (ES5 subset).  Implemented by the browser work. */
#include "js.h"

__attribute__((weak)) int js_eval(const char *src, stream_t *out, char *err, size_t errcap) {
    UNUSED(src); UNUSED(out);
    if (err && errcap) ksnprintf(err, errcap, "no JavaScript engine");
    return -ENOSYS;
}

__attribute__((weak)) int js_run(const char *src, stream_t *out, char *err, size_t errcap) {
    return js_eval(src, out, err, errcap);
}

__attribute__((weak)) bool js_selftest(void) { return false; }
