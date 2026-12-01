/* Deliberately touches an unmapped address: Spiral must kill only this
 * process and return control to the shell.
 */
static long syscall3(long n, long a, long b, long c) {
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return ret;
}

static long sys_write(const char *s, long len) {
    return syscall3(1, 1, (long)s, len);
}

int main(void) {
    const char *msg = "fault test: writing to address 0x0 ...\n";
    long len = 0;
    while (msg[len]) len++;
    sys_write(msg, len);
    volatile int *p = (volatile int *)0;
    *p = 0x1337;
    sys_write("fault test: still alive (this line must never print)\n", 53);
    return 0;
}
