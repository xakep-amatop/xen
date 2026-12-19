/* SPDX-License-Identifier: GPL-2.0-only */
#include "arm-gic-test.h"

/* Compare both aliases, including the other 31 bits of this bank. */
.macro expect_active value
    ldr w0, [x19, #0x300]       /* GICD_ISACTIVER0 */
    ldr w1, [x19, #0x380]       /* GICD_ICACTIVER0 */
    cmp w0, w1
    b.ne failed
    mov w1, #\value
    cmp w0, w1
    b.ne failed
.endm

boot:
    init_cpu
    mov w0, #1
    str w0, [x19]
    mov w0, #0x20
    orr w0, w0, #0x80000000     /* PPI 31 and SGI 5 */
    str w0, [x19, #0x100]
    dsb sy
    start_cpu 1, other_bank
    mov w0, #5
    movk w0, #0x0200, lsl #16   /* GICD_SGIR, target self */
    str w0, [x19, #0xf00]
    dsb sy
    expect_active 0
    ack 5
    expect_active 32

    adr x6, stage
    mov w0, #1
    stlr w0, [x6]               /* Keep SGI 5 active while vCPU1 reads. */
1:  ldar w0, [x6]
    cmp w0, #2
    b.ne 1b
    eoi
    expect_active 0

    mov w0, #0x80000000
    str w0, [x19, #0x200]       /* Set PPI 31 pending in software. */
    dsb sy
    expect_active 0
    ack 31
    expect_active 0x80000000
    eoi
    expect_active 0
    print passed
    end_test

other_bank:
    init_cpu
    adr x6, stage
2:  ldar w0, [x6]
    cbz w0, 2b
    expect_active 0
    mov w0, #2
    stlr w0, [x6]
3:  wfe
    b 3b

failed:
    print failure
    end_test
passed: .ascii "PASS: banked active SGI and PPI reads\n"
.set passed_len, . - passed
failure: .ascii "FAIL: banked active SGI and PPI reads\n"
.set failure_len, . - failure
.balign 4
stage: .word 0
image_end:
