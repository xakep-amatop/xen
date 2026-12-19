/* SPDX-License-Identifier: GPL-2.0-only */
#include "arm-gic-test.h"

#define SGI 5

.macro send_sgi
    mov x5, #GICD_BASE
    mov w6, #SGI
    movk w6, #4, lsl #16        /* target vCPU 2 */
    str w6, [x5, #0xf00]        /* GICD_SGIR */
    dsb sy
.endm

boot:
    mov x5, #GICD_BASE
    mov w6, #1
    str w6, [x5]                /* GICD_CTLR */
    dsb sy
    start_cpu 2, receiver
    adr x10, stage
1:  ldar w6, [x10]
    cbz w6, 1b
    send_sgi
    start_cpu 1, sender
    b idle

sender:
    send_sgi
    adr x10, stage
    mov w6, #2                  /* Both SGIR writes have completed. */
    stlr w6, [x10]
idle:
    wfe
    b idle

receiver:
    msr daifset, #2             /* Poll the IAR directly. */
    mov x5, #GICD_BASE
    mov w6, #(1 << SGI)
    str w6, [x5, #0x100]        /* GICD_ISENABLER0 */
    mov x19, #GICC_BASE
    mov w6, #0xff
    str w6, [x19, #4]           /* GICC_PMR */
    mov w6, #1
    str w6, [x19]               /* GICC_CTLR, combined EOI and deactivate */
    dsb sy
    isb
    adr x10, stage
    stlr w6, [x10]              /* Receiver ready. */
2:  ldar w6, [x10]
    cmp w6, #2
    b.ne 2b

    adr x20, sources
    mov w21, #0                 /* Number of acknowledgements */
    mov w22, #0                 /* Set of acknowledged sender IDs */
    mrs x23, cntvct_el0
    mrs x24, cntfrq_el0
    add x23, x23, x24, lsl #1   /* Two-second deadline */
poll:
    ldr w4, [x19, #12]          /* GICC_IAR */
    ubfx w5, w4, #0, #10
    cmp w5, #1023
    b.ne acknowledge
    mrs x6, cntvct_el0
    cmp x6, x23
    b.lo poll
    b report
acknowledge:
    str w4, [x19, #16]          /* GICC_EOIR needs the complete IAR. */
    dsb sy
    cmp w5, #SGI
    b.ne failed
    ubfx w5, w4, #10, #3
    add w6, w5, #'0'
    strb w6, [x20], #2          /* One character per comma-separated ID. */
    mov w6, #1
    lsl w6, w6, w5
    orr w22, w22, w6
    add w21, w21, #1
    cmp w21, #2
    b.lo poll
report:
    print result
    cmp w22, #3                 /* One acknowledgement each for 0 and 1. */
    b.ne failed
    print passed
    b poweroff
failed:
    print failure
poweroff:
    movz w0, #8
    movk w0, #0x8400, lsl #16   /* PSCI SYSTEM_OFF */
    hvc #0
    b idle

result:  .ascii "SGI 5: vCPU2 read GICC_IAR source IDs "
sources: .ascii "-,-\n"
.set result_len, . - result
passed:  .ascii "PASS: vCPU2 acknowledged SGI 5 from both vCPU0 and vCPU1\n"
.set passed_len, . - passed
failure: .ascii "FAIL: SGI sender test\n"
.set failure_len, . - failure
.balign 4
stage: .word 0
image_end:
