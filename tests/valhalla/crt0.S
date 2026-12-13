.syntax unified
.cpu arm7tdmi
.section .text.start,"ax"
.arm
.global _start
_start:
    b 1f
    .space 188            /* header: logo/title/checksum left zero (BIOS HLE) */
1:  mov r0, #0x1f
    msr cpsr_c, r0
    ldr sp, =0x03007E00
    ldr r0, =main
    bx r0
.pool
