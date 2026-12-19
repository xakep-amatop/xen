/* SPDX-License-Identifier: GPL-2.0-only */
/* Arm64 Dom0 image and console support for QEMU virt. */
#define GICD_BASE 0x08000000
#define GICC_BASE 0x08010000

.text
.global _start
_start:
    b boot
    .long 0
    .quad 0x80000               /* Arm64 Image header */
    .quad image_end - _start
    .quad 0, 0, 0, 0
    .long 0x644d5241
    .long 0

.macro start_cpu id, entry
    movz w0, #3
    movk w0, #0xc400, lsl #16   /* PSCI CPU_ON, 64-bit */
    mov x1, #\id
    adr x2, \entry
    mov x3, #0
    hvc #0
    cbnz w0, failed
.endm

.macro print label
    mov w0, #0                  /* CONSOLEIO_write */
    mov w1, #\label\()_len
    adr x2, \label
    mov x16, #18                /* __HYPERVISOR_console_io */
    hvc #0xea1
.endm

/* GICv2 MMIO access. x19 is the distributor and x20 is the CPU interface. */
.macro init_cpu
    msr daifset, #2
    mov x19, #GICD_BASE
    mov x20, #GICC_BASE
    mov w0, #0xff
    str w0, [x20, #4]           /* GICC_PMR */
    mov w0, #1
    str w0, [x20]               /* GICC_CTLR, combined EOI/deactivation */
    dsb sy
    isb
.endm

.macro ack irq
    mrs x2, cntvct_el0
    mrs x3, cntfrq_el0
    add x2, x2, x3
.Lpoll\@:
    ldr w4, [x20, #12]
    and w5, w4, #0x3ff
    cmp w5, #\irq
    b.eq .Lacked\@
    cmp w5, #1023
    b.ne failed
    mrs x3, cntvct_el0
    cmp x3, x2
    b.lo .Lpoll\@
    b failed
.Lacked\@:
.endm

.macro eoi
    str w4, [x20, #16]
    dsb sy
.endm

.macro end_test
    movz w0, #8
    movk w0, #0x8400, lsl #16   /* PSCI SYSTEM_OFF */
    hvc #0
.Lstop\@:
    wfe
    b .Lstop\@
.endm
