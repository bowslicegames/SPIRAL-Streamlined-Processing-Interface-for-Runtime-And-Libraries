/* Spiral - JavaScript engine self-test */
#include "js_impl.h"

typedef struct {
    char buf[4096];
    char err[224];
    int  rc;
} jout;

static bool js_case(const char *src, jout *o) {
    memset(o, 0, sizeof *o);
    pipe_t *pipe = pipe_new(sizeof o->buf);
    if (!pipe) { ksnprintf(o->err, sizeof o->err, "no pipe"); return false; }
    stream_t *s = stream_for_pipe(pipe);
    if (!s) { pipe_free(pipe); ksnprintf(o->err, sizeof o->err, "no stream"); return false; }
    o->rc = js_eval(src, s, o->err, sizeof o->err);
    size_t n = pipe_len(pipe);
    if (n >= sizeof o->buf) n = sizeof o->buf - 1;
    pipe_read(pipe, o->buf, n);
    o->buf[n] = 0;
    kfree(s);
    pipe_free(pipe);
    return o->rc == 0;
}

static bool want(jctx *unused, const char *src, const char *expected) {
    UNUSED(unused);
    jout o;
    bool ok = js_case(src, &o) && strstr(o.buf, expected) != NULL;
    if (!ok)
        kprintf("  js: '%s' -> '%s' (wanted '%s')%s%s\n", src, o.buf, expected,
                o.err[0] ? " err: " : "", o.err);
    return ok;
}

static bool want_err(const char *src, const char *needle) {
    jout o;
    bool ok = !js_case(src, &o) && strstr(o.err, needle) != NULL;
    if (!ok)
        kprintf("  js: '%s' should fail with '%s' (got rc=%d err='%s')\n",
                src, needle, o.rc, o.err);
    return ok;
}

/* 300 nested parentheses exceed the parser's recursion guard: it must report
 * a parse error, not overflow the kernel stack. */
static bool deep_case(void) {
    static char src[1024];
    int i = 0;
    for (; i < 300; i++) src[i] = '(';
    src[i++] = '1';
    for (int k = 0; k < 300; k++) src[i++] = ')';
    src[i] = 0;
    jout o;
    bool ok = !js_case(src, &o) && strstr(o.err, "nested too deeply") != NULL;
    if (!ok) kprintf("  js: deep nesting -> rc=%d err='%s'\n", o.rc, o.err);
    return ok;
}

static int js_checks_run;

bool js_selftest(void) {
    uint64_t used0 = 0, peak = 0, freeb = 0;
    heap_stats(&used0, &peak, &freeb);
    bool ok = true;
    js_checks_run = 0;

#define CHECK_WANT(src, want_s) do { js_checks_run++; if (!want(NULL, src, want_s)) ok = false; } while (0)
#define CHECK_ERR(src, msg) do { js_checks_run++; if (!want_err(src, msg)) ok = false; } while (0)

    CHECK_WANT("1+2*3", "7");
    CHECK_WANT("(1+2)*3", "9");
    CHECK_WANT("10/4", "2.5");
    CHECK_WANT("7%4", "3");
    CHECK_WANT("2*3+4*5", "26");
    CHECK_WANT("'a'+'b'+1", "ab1");
    CHECK_WANT("1/3", "0.333333");
    CHECK_WANT("1e3", "1000");
    CHECK_WANT("0x1f", "31");
    CHECK_WANT("typeof 1", "number");
    CHECK_WANT("typeof missingName", "undefined");
    CHECK_WANT("!0 && 'yes'", "yes");
    CHECK_WANT("0 || 'fallback'", "fallback");
    CHECK_WANT("1 < 2 ? 'lt' : 'ge'", "lt");
    CHECK_WANT("1 === '1'", "false");
    CHECK_WANT("NaN === NaN", "false");
    CHECK_WANT("null == undefined", "true");
    CHECK_WANT("var x = 5; x += 2; x", "7");
    CHECK_WANT("var q = 2; q *= 3; q -= 1; q", "5");
    CHECK_WANT("var i=0; while(i<5)i++; i", "5");
    CHECK_WANT("var s=0; for(var i=1;i<=4;i++)s+=i; s", "10");
    CHECK_WANT("var d=0; do { d++ } while(d<3); d", "3");
    CHECK_WANT("function f(n){return n<2?1:n*f(n-1)} f(6)", "720");
    CHECK_WANT("function mk(a){return function(b){return a+b}} mk(10)(5)", "15");
    CHECK_WANT("var o={a:1,b:2}; o.a+o['b']", "3");
    CHECK_WANT("var a=[1,2,3]; a.push(4); a.length", "4");
    CHECK_WANT("[1,2,3].map(function(x){return x*2}).join(',')", "2,4,6");
    CHECK_WANT("[1,2,3,4].filter(function(x){return x%2==0}).length", "2");
    CHECK_WANT("[1,2,3,4].reduce(function(a,b){return a+b},0)", "10");
    CHECK_WANT("[3,1,2].sort(function(a,b){return a-b}).join('')", "123");
    CHECK_WANT("var ar=[1,2,3]; ar.splice(1,1,9); ar.join('')", "193");
    CHECK_WANT("var acc=[]; for(var k in {a:1,b:2}) acc.push(k); acc.length", "2");
    CHECK_WANT("'  Hello '.trim().toUpperCase()", "HELLO");
    CHECK_WANT("'a,b,c'.split(',').length", "3");
    CHECK_WANT("'abcdef'.substring(1,4)", "bcd");
    CHECK_WANT("'abcdef'.slice(-2)", "ef");
    CHECK_WANT("'abcabc'.replace('b','X')", "aXcabc");
    CHECK_WANT("parseInt('42px')", "42");
    CHECK_WANT("parseInt('ff',16)", "255");
    CHECK_WANT("parseFloat('3.5rest')", "3.5");
    CHECK_WANT("isNaN('x')", "true");
    CHECK_WANT("Math.max(3,7,5)", "7");
    CHECK_WANT("Math.floor(2.9)+Math.ceil(2.1)", "5");
    CHECK_WANT("Math.sqrt(81)", "9");
    CHECK_WANT("Math.pow(2,10)", "1024");
    CHECK_WANT("var r; try { throw 'boom' } catch(e){ r=e } r", "boom");
    CHECK_WANT("var ord=[]; try{ord.push(1)}finally{ord.push(2)} ord.join('')", "12");
    CHECK_WANT("var ord2=[]; try{throw 1}catch(e){ord2.push(2)}finally{ord2.push(3)} ord2.join('')", "23");
    CHECK_WANT("function C(x){this.x=x} var c=new C(9); c.x", "9");
    CHECK_WANT("var obj={n:1,inc:function(){this.n++}}; obj.inc(); obj.n", "2");
    CHECK_WANT("Object.keys({a:1,b:2}).length", "2");
    CHECK_WANT("Array.isArray([1])", "true");
    CHECK_WANT("JSON.stringify({a:1,b:[true,null,'x']})", "{\"a\":1,\"b\":[true,null,\"x\"]}");
    CHECK_WANT("JSON.parse('{\"a\":[1,2]}').a[1]", "2");
    CHECK_WANT("var f=function(a,b){return a+b}; f.apply(null,[2,3])", "5");
    CHECK_WANT("var f2=function(a){return this.n+a}; f2.call({n:5},2)", "7");
    CHECK_WANT("typeof (void 0)", "undefined");
    CHECK_WANT("var z; z === undefined", "true");
    CHECK_WANT("'a\\nb'.indexOf('\\n')", "1");
    CHECK_WANT("var h=0; for(var j=0;j<3;j++){ if(j==1) continue; h+=j } h", "2");
    CHECK_WANT("var b=0; for(var j2=0;j2<5;j2++){ if(j2==2) break; b+=j2 } b", "1");
    CHECK_WANT("var i2=1; var j2=i2++; [i2,j2].join('')", "21");
    CHECK_WANT("var k2=1; var l2=++k2; [k2,l2].join('')", "22");
    CHECK_WANT("function ctr(){var n=0; return function(){return ++n}} var cf=ctr(); cf(); cf()", "2");
    CHECK_WANT("function g(){throw 'x'} var ce; try{g()}catch(e){ce='caught:'+e} ce", "caught:x");
    CHECK_WANT("var ai=1\nvar bi=2\nai+bi", "3");
    CHECK_WANT("'v='+true", "v=true");
    CHECK_WANT("var la=[1,2,3]; la.length=1; la.join('')", "1");
    CHECK_WANT("var od={a:1,b:2}; delete od.a; Object.keys(od).join('')", "b");
    CHECK_WANT("JSON.stringify([undefined,function(){},1])", "[null,null,1]");
    CHECK_WANT("Math.abs(-3.5)", "3.5");
    CHECK_WANT("100/4", "25");
    CHECK_WANT("0.1+0.2", "0.3");
    CHECK_WANT("var nest={a:{b:[{c:7}]}}; nest.a.b[0].c", "7");
    CHECK_WANT("function hv(){return typeof vh; var vh=3} hv()", "undefined");
    CHECK_WANT("var pre=1; function shadow(){var pre; return pre} typeof shadow()", "undefined");
    CHECK_WANT("function outer(x){return function(y){return function(z){return x+y+z}}} outer(1)(2)(3)", "6");

    CHECK_ERR("var = ;", "line");
    CHECK_ERR("function r(){return r()} r()", "recursion");
    js_checks_run++;
    if (!deep_case()) ok = false;
    CHECK_ERR("nosuchname", "not defined");
    CHECK_ERR("while(true){}", "execution limit");
    CHECK_ERR("null.x", "cannot read property");
    CHECK_ERR("var y = ;", "line");

    uint64_t used1 = 0, peak1 = 0, free1 = 0;
    heap_stats(&used1, &peak1, &free1);
    if (used1 > used0 + 64) {
        kprintf("  js: arena leak: heap %lu -> %lu bytes\n",
                (unsigned long)used0, (unsigned long)used1);
        ok = false;
    }

    if (ok)
        kprintf("  js: %d language vectors, %lu bytes heap after the last script\n",
                js_checks_run, (unsigned long)(used1 - used0));
    else
        kprintf("  js: %d vectors, failures above\n", js_checks_run);
#undef CHECK_WANT
#undef CHECK_ERR
    return ok;
}
