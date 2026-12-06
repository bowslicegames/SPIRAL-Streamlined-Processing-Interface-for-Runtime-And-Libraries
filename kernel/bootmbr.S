/* Spiral stage-1 boot sector.
 *
 * The installer copies the first 446 bytes of this image into LBA 0 and keeps
 * the partition table that follows it, so one boot sector works for a fresh
 * GPT disk and for a dual-boot disk that already had partitions.
 *
 * It reads the boot menu (stage 2) from the Spiral boot partition and jumps
 * to it.  Nothing here parses a filesystem: the only datum it needs is the
 * partition's start LBA, patched into SPIRAL_MBR_PATCH_OFFSET, which the
 * installer also records in the boot header for the other way round.
 */
.code16
.section .text
.globl _mbr_start
_mbr_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw $0x7C00, %sp
    sti
    movb %dl, drive
    movw $msg_boot, %si
    call mbr_puts

    /* The whole chain uses LBA reads; a BIOS without them cannot load it. */
    movb drive, %dl
    movw $0x55AA, %bx
    movb $0x41, %ah
    int $0x13
    jc  1f
    cmpw $0xAA55, %bx
    je  2f
1:  movw $msg_nolba, %si
    call mbr_puts
    jmp mbr_halt

2:  movl boot_lba, %eax
    incl %eax
    movl %eax, dap_lba
    movl $0, dap_lba+4
    movw $dap, %si
    movb drive, %dl
    movb $0x42, %ah
    int $0x13
    jc  3f

    /* Pass the partition start and the drive to stage 2 in low memory:
     * registers are not preserved across the BIOS calls above. */
    movl boot_lba, %eax
    movl %eax, 0x7BF0
    movb drive, %al
    movb %al, 0x7BF4
    ljmp $0x0000, $0x8000

3:  movw $msg_read, %si
    call mbr_puts
mbr_halt:
    cli
1:  hlt
    jmp 1b

mbr_puts:
    lodsb
    testb %al, %al
    jz  1f
    movb $0x0E, %ah
    movw $0x0007, %bx
    int $0x10
    jmp mbr_puts
1:  ret

.align 4
drive:  .byte 0
dap:
    .byte 0x10, 0
dap_count: .word 16
dap_off:   .word 0x8000
dap_seg:   .word 0x0000
dap_lba:   .long 0, 0

msg_boot:  .asciz "Spiral\r\n"
msg_nolba: .asciz "boot: BIOS has no LBA disk support\r\n"
msg_read:  .asciz "boot: cannot read the Spiral boot partition\r\n"

/* Patch area and the partition table: the installer writes the table and
 * checks the magic before it trusts the field. */
.org 430, 0x90
boot_lba:  .long 0
mbr_magic: .ascii "SPBT"
.org 446, 0
