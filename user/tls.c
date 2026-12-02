/* Set FS base to a private page, fork, and have the child move FS base to a
 * different page.  A scheduler that restores FS on every switch must leave the
 * parent reading 7 and the child 9. */
static long syscall6(long n, long a, long b, long c, long d, long e, long f) {
    long ret;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "=a"(ret)
                     : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}

static volatile int parent_cell = 7;
static volatile int child_cell;

int main(void) {
    syscall6(158, 0x1002, (long)&parent_cell, 0, 0, 0, 0); /* arch_prctl FS */
    long pid = syscall6(57, 0, 0, 0, 0, 0, 0);              /* fork */
    if (pid == 0) {
        syscall6(158, 0x1002, (long)&child_cell, 0, 0, 0, 0);
        __asm__ volatile("movl $9, %%fs:0" ::: "memory");
    }
    int value = 0;
    __asm__ volatile("movl %%fs:0, %0" : "=r"(value));
    char mark[3] = { pid == 0 ? 'C' : 'P', (char)('0' + value), '\n' };
    for (int i = 0; i < 8000; i++) {
        if ((i & 127) == 0)
            syscall6(1, 1, (long)mark, sizeof mark, 0, 0, 0);
    }
    return 0;
}
