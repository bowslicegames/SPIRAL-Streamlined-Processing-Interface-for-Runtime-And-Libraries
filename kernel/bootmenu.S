/* Spiral stage-2 boot menu.
 *
 * Loaded by stage 1 at 0x8000 in 16-bit real mode.  It validates the boot
 * header, offers "Spiral OS" and, on a dual-boot disk, the bootloader that
 * was in the MBR before the install, then copies the kernel segments to
 * their load addresses and enters protected mode.  The copies go through
 * unreal mode: the segment limits are raised in protected mode, the CPU is
 * returned to real mode, and 32-bit offsets then reach above 1 MiB while the
 * BIOS still provides the disk reads.
 *
 * `kernel/include/bootdisk.h` is the layout contract; the H_* offsets below
 * must match that struct.
 */
.set H_MAGIC,        0
.set H_VERSION,      8
.set H_FLAGS,       12
.set H_BOOT_LBA,    16
.set H_STAGE2_LBA,  20
.set H_STAGE2_SEC,  24
.set H_ORIG_MBR,    28
.set H_OTHER_LBA,   32
.set H_MENU_TICKS,  36
.set H_SEGMENTS,    40
.set H_SEG,         44
.set H_TITLE,       84
.set H_CRC,        148

.set SEG_SIZE,      20
.set SEG_LBA,        0
.set SEG_SECTORS,    4
.set SEG_LOAD,       8
.set SEG_BYTES,     12
.set SEG_SUM,       16

.set CHUNK_SECTORS, 128
.set CHUNK_BUF,     0x20000
.set MB_INFO,       0x10000
.set BOOT_MAGIC,    0x2BADB002

.code16
.section .text
.globl _menu_start
_menu_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw $0x7000, %sp
    sti
    movl 0x7BF0, %eax
    movl %eax, boot_lba
    movb 0x7BF4, %al
    movb %al, drive

    call read_header
    jc  fail_read
    cmpl $0x4F425053, hdr+H_MAGIC        /* "SPBO" */
    jne fail_magic
    cmpl $0x3130544F, hdr+H_MAGIC+4      /* "OT01" */
    jne fail_magic
    cmpl $2, hdr+H_VERSION
    jne fail_magic
    movl hdr+H_SEGMENTS, %eax
    testl %eax, %eax
    jz  fail_magic
    cmpl $2, %eax
    ja  fail_magic
    /* The header carries a CRC-32 of its own bytes; the magic above cannot
     * catch a header that was corrupted in place. */
    movl $0xFFFFFFFF, %ebx
    movl $148, %ecx
    movw $hdr, %si
1:  movzbl (%si), %eax
    xorl %eax, %ebx
    movl $8, %edx
2:  shrl $1, %ebx
    jnc  3f
    xorl $0xEDB88320, %ebx
3:  decl %edx
    jnz  2b
    incw %si
    loop 1b
    notl %ebx
    cmpl hdr+H_CRC, %ebx
    jne fail_magic

    movw $msg_menu, %si
    call puts
    movw $hdr+H_TITLE, %si
    call puts
    movw $msg_eol, %si
    call puts
    movw $msg_opt1, %si
    call puts
    testl $1, hdr+H_FLAGS
    jz  1f
    movw $msg_opt2, %si
    call puts
1:  movw $msg_wait, %si
    call puts

    /* Countdown in 18.2 Hz BIOS ticks.  A key wins at any point; with no key
     * the first entry boots when the deadline passes. */
    call get_ticks
    movl %eax, deadline
    movl hdr+H_MENU_TICKS, %eax
    testl %eax, %eax
    jnz 2f
    movl $91, %eax                     /* 5 seconds */
2:  addl %eax, deadline
wait_key:
    movb $1, %ah
    int $0x16
    pushfw
    call fixds
    popfw
    jz  3f
    movb $0, %ah
    int $0x16
    pushfw
    call fixds
    popfw
    cmpb $'1', %al
    je  boot_spiral
    cmpb $'2', %al
    jne wait_key
    testl $1, hdr+H_FLAGS
    jz  wait_key
    jmp chainload
3:  call get_ticks
    cmpl deadline, %eax
    jb  wait_key
    jmp boot_spiral

/* ------------------------------------------------------------ boot spiral */

boot_spiral:
    movw $msg_load, %si
    call puts
    movl $0, seg_index
load_segment:
    movl seg_index, %eax
    cmpl hdr+H_SEGMENTS, %eax
    jae start_kernel
    imull $SEG_SIZE, %eax, %edx
    movl %edx, seg_ptr
    incl seg_index

    movl hdr+H_SEG+SEG_LBA(%edx), %eax
    movl %eax, io_lba
    movl hdr+H_SEG+SEG_SECTORS(%edx), %eax
    movl %eax, io_left
    testl %eax, %eax
    jz  load_segment
    movl hdr+H_SEG+SEG_LOAD(%edx), %eax
    movl %eax, io_dst
    movl $0, io_sum

load_chunk:
    movl io_left, %eax
    testl %eax, %eax
    jz  segment_done
    cmpl $CHUNK_SECTORS, %eax
    jbe 1f
    movl $CHUNK_SECTORS, %eax
1:  movw %ax, dap_count
    movl io_lba, %eax
    movl %eax, dap_lba
    movl $0, dap_lba+4
    movw $0x0000, dap_off             /* 0x2000:0000 = 0x20000 */
    movw $0x2000, dap_seg
    call fixds
    movw $dap, %si
    movb drive, %dl
    movb $0x42, %ah
    int $0x13
    jc  fail_read

    call enter_unreal

    movl $CHUNK_BUF, %esi
    movzwl dap_count, %ecx
    shll $9, %ecx
    pushl %ecx
    shrl $2, %ecx
    xorl %edx, %edx
1:  addr32 lodsl
    addl %eax, %edx
    decl %ecx
    jnz 1b
    addl %edx, io_sum

    popl %ecx
    shrl $2, %ecx
    movl $CHUNK_BUF, %esi
    movl io_dst, %edi
    addr32 rep movsl
    /* Spot-check that the copy really reached the high address: a BIOS or a
     * segment limit can silently leave the destination untouched. */
    movl $CHUNK_BUF, %esi
    movl io_dst, %edi
    addr32 movl (%esi), %eax
    addr32 movl (%edi), %ebx
    cmpl %eax, %ebx
    jne fail_copy

    movzwl dap_count, %eax
    addl %eax, io_lba
    subl %eax, io_left
    shll $9, %eax
    addl %eax, io_dst
    jmp load_chunk

segment_done:
    movl seg_ptr, %ebx
    movl hdr+H_SEG+SEG_SUM(%ebx), %eax
    cmpl %eax, io_sum
    jne fail_sum
    movw $msg_segok, %si
    call puts
    jmp load_segment

/* The kernel is already copied.  Build a Multiboot 1 information block the
 * same way a firmware loader would, then jump to the shim. */
start_kernel:
    movw $msg_start, %si
    call puts
    call get_mem_kb
    call enter_unreal
    movl $MB_INFO, %edi
    movl $32, %ecx
    xorl %eax, %eax
    addr32 rep stosl

    movl $MB_INFO, %edi
    addr32 movl $0x203, (%edi)          /* mem_lower | mem_upper | loader name */
    addr32 movl $639, 4(%edi)
    movl mem_upper_kb, %eax
    addr32 movl %eax, 8(%edi)
    movl $msg_loader, %eax
    addr32 movl %eax, 64(%edi)

    cli
    lgdt gdt_desc
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmp $0x18, $pm_entry
.code32
pm_entry:
    movw $0x20, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss
    movl $0x9000, %esp
    movl $BOOT_MAGIC, %eax
    movl $MB_INFO, %ebx
    movl hdr+H_SEG+SEG_LOAD, %ecx
    jmp *%ecx
.code16

/* ------------------------------------------------------- previous loader */

/* Rebuild the sector that was in LBA 0 before the install, but with the
 * current partition table, and run it.  The table is what the previous
 * bootloader reads; its code is what it executes, so a disk that booted
 * before the install keeps booting from this menu entry. */
chainload:
    movl hdr+H_ORIG_MBR, %eax
    testl %eax, %eax
    jz  fail_magic
    movl %eax, dap_lba
    movl $0, dap_lba+4
    movw $1, dap_count
    movw $0x6000, dap_off
    call fixds
    movw $dap, %si
    movb drive, %dl
    movb $0x42, %ah
    int $0x13
    jc  fail_read

    movl $0, dap_lba
    movl $0, dap_lba+4
    movw $0x7000, dap_off
    call fixds
    movw $dap, %si
    movb drive, %dl
    movb $0x42, %ah
    int $0x13
    jc  fail_read

    call fixds
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw $0x6000, %si
    movw $0x7C00, %di
    movw $446, %cx
    rep movsb
    movw $0x7000+446, %si
    movw $0x7C00+446, %di
    movw $66, %cx
    rep movsb
    movb drive, %dl
    ljmp $0x0000, $0x7C00

/* -------------------------------------------------------------- utilities */

read_header:
    movl boot_lba, %eax
    movl %eax, dap_lba
    movl $0, dap_lba+4
    call fixds
    movw $1, dap_count
    movw $hdr, dap_off
    movw $0x0000, dap_seg
    movw $dap, %si
    movb drive, %dl
    movb $0x42, %ah
    int $0x13
    ret

/* Reload DS with 0000.  A BIOS call is allowed to return with DS pointing at
 * its own data (SeaBIOS leaves DS=0x0010 after int 10h), and our variables
 * and strings live at 0000, so every BIOS call must be followed by this. */
fixds:
    pushw %ax
    xorw %ax, %ax
    movw %ax, %ds
    popw %ax
    ret

/* EAX = 32-bit BIOS tick counter. */
get_ticks:
    movb $0, %ah
    int $0x1A
    shll $16, %ecx
    movzwl %dx, %eax
    orl %ecx, %eax
    call fixds
    ret

/* mem_upper_kb = KiB of RAM above the first megabyte. */
get_mem_kb:
    movw $0xE801, %ax
    int $0x15
    jc  1f
    movzwl %ax, %eax
    movzwl %bx, %ebx
    shll $6, %ebx
    addl %ebx, %eax
    jmp 2f
1:  movw $0x88, %ax
    int $0x15
    movzwl %ax, %eax
2:  testl %eax, %eax
    jnz 3f
    movl $65536, %eax                  /* 64 MiB when the BIOS says nothing */
3:  call fixds
    movl %eax, mem_upper_kb
    ret

/* Raise the data-segment limits to 4 GiB and return to real mode.  The
 * hidden descriptor stays cached until a segment register is reloaded, so
 * DS/ES keep the flat limit while the CPU runs 16-bit BIOS code.  Called
 * before every high copy because a BIOS call may reload them. */
enter_unreal:
    cli
    call fixds
    lgdt gdt_desc
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmp $0x08, $1f
1:  movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movl %cr0, %eax
    andl $0xFFFFFFFE, %eax
    movl %eax, %cr0
    ljmp $0x0000, $2f
2:  sti
    ret

/* Print through the BIOS and mirror to COM1, so a serial console shows the
 * menu and every failure message on machines where the screen is not
 * visible.  A write to an absent UART is harmless. */
puts:
1:  call fixds
    lodsb
    testb %al, %al
    jz  4f
    pushw %ax
    movw $0x3F8, %dx
    cmpb $'\n', %al
    jne 3f
    pushw %ax
    movb $0x0D, %al
    outb %al, %dx
    popw %ax
3:  outb %al, %dx
    popw %ax
    cmpb $'\n', %al
    jne 2f
    movb $0x0D, %al
    movb $0x0E, %ah
    movw $0x0007, %bx
    int $0x10
    movb $0x0A, %al
    movb $0x0E, %ah
    movw $0x0007, %bx
    int $0x10
    jmp 1b
2:  movb $0x0E, %ah
    movw $0x0007, %bx
    int $0x10
    jmp 1b
4:  ret

fail_magic:
    movw $msg_badhdr, %si
    jmp fail
fail_read:
    movw $msg_readerr, %si
    jmp fail
fail_copy:
    movw $msg_badcopy, %si
    jmp fail
fail_sum:
    movw $msg_badsum, %si
fail:
    cli
    call puts
    movw $msg_halt, %si
    call puts
1:  hlt
    jmp 1b

/* --------------------------------------------------------------- storage */

.align 8
gdt:
    .quad 0
    .quad 0x008f9b000000ffff           /* 0x08: 16-bit code, 4 GiB (G=1, D=0) */
    .quad 0x00cf92000000ffff           /* 0x10: data, 4 GiB (G=1) */
    .quad 0x00cf9a000000ffff           /* 0x18: 32-bit code */
    .quad 0x00cf92000000ffff           /* 0x20: 32-bit data */
gdt_end:
gdt_desc:
    .word gdt_end-gdt-1
    .long gdt

.align 4
drive:        .byte 0
boot_lba:     .long 0
seg_index:    .long 0
seg_ptr:      .long 0
io_lba:       .long 0
io_left:      .long 0
io_dst:       .long 0
io_sum:       .long 0
deadline:     .long 0
mem_upper_kb: .long 0

dap:
    .byte 0x10, 0
dap_count: .word 0
dap_off:   .word 0
dap_seg:   .word 0
dap_lba:   .long 0, 0

hdr:       .skip 512

msg_load:    .asciz "boot: loading the kernel\r\n"
msg_segok:   .asciz "boot: segment loaded\r\n"
msg_start:   .asciz "boot: entering the kernel\r\n"
msg_menu:    .asciz "\r\nSpiral boot menu\r\n\r\n"
msg_eol:     .asciz "\r\n"
msg_opt1:    .asciz "  1) Boot the installed Spiral OS\r\n"
msg_opt2:    .asciz "  2) Previous bootloader (the disk's old MBR)\r\n"
msg_wait:    .asciz "\r\nSelect 1 or 2; entry 1 boots automatically.\r\n"
msg_loader:  .asciz "spiral-boot"
msg_badhdr:  .asciz "boot: no valid Spiral boot header\r\n"
msg_readerr: .asciz "boot: disk read failed\r\n"
msg_badsum:  .asciz "boot: kernel image checksum mismatch\r\n"
msg_badcopy: .asciz "boot: kernel copy did not reach its load address\r\n"
msg_halt:    .asciz "boot: stopped\r\n"
