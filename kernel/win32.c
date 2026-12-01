/* Spiral - Win32 personality: the kernel32 subset our PE loader resolves */
#include "proc.h"
#include "win32.h"

static const char *api_names[WIN32_COUNT] = {
    [WIN32_EXITPROCESS]      = "ExitProcess",
    [WIN32_GETSTDHANDLE]     = "GetStdHandle",
    [WIN32_WRITEFILE]        = "WriteFile",
    [WIN32_WRITECONSOLEA]    = "WriteConsoleA",
    [WIN32_GETCOMMANDLINEA]  = "GetCommandLineA",
    [WIN32_SLEEP]            = "Sleep",
    [WIN32_GETTICKCOUNT64]   = "GetTickCount64",
    [WIN32_GETLASTERROR]     = "GetLastError",
    [WIN32_SETLASTERROR]     = "SetLastError",
    [WIN32_VIRTUALALLOC]     = "VirtualAlloc",
    [WIN32_GETMODULEHANDLEA] = "GetModuleHandleA",
    [WIN32_GETPROCADDRESS]   = "GetProcAddress",
    [WIN32_LSTRLENA]         = "lstrlenA",
};

int win32_lookup(const char *name) {
    for (int i = 0; i < WIN32_COUNT; i++)
        if (api_names[i] && !strcmp(api_names[i], name)) return i;
    return -1;
}

static bool user_writable(uint64_t addr, size_t len) {
    return user_range_writable(addr, len);
}

long win32_syscall(uint64_t id, uint64_t a0, uint64_t a1, uint64_t a2,
                   uint64_t a3, uint64_t a4, uint64_t a5) {
    proc_t *p = current_proc;
    if (!p) return 0;
    (void)a4; (void)a5;

    switch (id) {
    case WIN32_GETSTDHANDLE:
        if ((int64_t)a0 == -11) return 1; /* STD_OUTPUT_HANDLE */
        if ((int64_t)a0 == -12) return 2; /* STD_ERROR_HANDLE  */
        return 0;

    case WIN32_WRITEFILE:
    case WIN32_WRITECONSOLEA: {
        stream_t *s = (a0 == 2) ? p->err : p->out;
        if (!user_range_ok(a1, a2)) { p->last_error = 6; return 0; }
        long n = stream_write(s, (const void *)a1, a2);
        if (a3 && user_writable(a3, 4)) *(uint32_t *)a3 = (uint32_t)(n > 0 ? n : 0);
        return 1;
    }

    case WIN32_EXITPROCESS:
        proc_exit((int)(a0 & 0xFF));

    case WIN32_GETCOMMANDLINEA:
        return (long)p->command_line_addr;

    case WIN32_SLEEP:
        arch_sleep_ms(a0);
        return 0;

    case WIN32_GETTICKCOUNT64:
        return (long)arch_ticks_ms();

    case WIN32_GETLASTERROR:
        return (long)p->last_error;

    case WIN32_SETLASTERROR:
        p->last_error = (uint32_t)a0;
        return 0;

    case WIN32_VIRTUALALLOC: {
        uint64_t size = ALIGN_UP(a1 ? a1 : 4096, PAGE_SIZE);
        uint64_t base = p->mmap_next;
        if (base + size >= USER_LIMIT) { p->last_error = 8; return 0; }
        if (user_ensure(base, size, UPROT_READ | UPROT_WRITE) < 0) { p->last_error = 8; return 0; }
        p->mmap_next = base + size + PAGE_SIZE;
        return (long)base;
    }

    case WIN32_GETMODULEHANDLEA:
        return (long)p->image_base;

    case WIN32_GETPROCADDRESS:
        p->last_error = 127;
        return 0;

    case WIN32_LSTRLENA: {
        size_t n = 0;
        while (n < 65536 && user_range_ok(a0 + n, 1) && *(const char *)(a0 + n)) n++;
        return (long)n;
    }

    default:
        kprintf("\033[33m[win32]\033[0m unimplemented import id %lu\n", id);
        p->last_error = 127;
        return 0;
    }
}
