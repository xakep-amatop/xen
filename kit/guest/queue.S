#include "arm-gic-test.h"
#define ITS 0x08080000
#define CBASER 0x80
#define CWRITER 0x88
#define CREADR 0x90

.macro read_state marker
    ldr w0, [x19]
    tbnz w0, #0, failed
    tbnz w0, #31, 1f
    print \marker
    b 2f
1:  print quiescent
2:
.endm

boot:
    msr daifset, #0xf
    mov x19, #ITS
    ldr w0, [x19]
    tbnz w0, #0, failed
    tbz w0, #31, failed
    adr x20, cmdq
    adr x0, device_table
    orr x0, x0, #(1 << 63)
    str x0, [x19, #0x100]
    adr x0, coll_table
    orr x0, x0, #(1 << 63)
    str x0, [x19, #0x108]
    orr x0, x20, #(1 << 63)
    str x0, [x19, #CBASER]
    str xzr, [x19, #CWRITER]
    dsb sy

    /* Enable once with an empty queue, disable, and observe quiescence. */
    mov w0, #1
    str w0, [x19]
    dsb sy
    ldr w0, [x19]
    tbz w0, #0, failed
    str wzr, [x19]
    dsb sy
    ldr w0, [x19]
    tbz w0, #31, failed
    tbnz w0, #0, failed
    print initial

    adr x21, coll_table
    mov w0, #0xffff
    strh w0, [x21]
    dsb sy

    /* Queue a valid MAPC (collection 0, RD 0) and SYNC while disabled. */
    mov x0, #9
    mov x1, #(1 << 63)
    stp x0, xzr, [x20]
    stp x1, xzr, [x20,#16]
    mov x0, #5
    stp x0, xzr, [x20,#32]
    stp xzr, xzr, [x20,#48]
    dc cvac, x20
    add x1, x20, #32
    dc cvac, x1
    dsb sy
    mov w0, #64
    str x0, [x19,#CWRITER]
    dsb sy
    ldr x0, [x19,#CWRITER]
    cmp x0, #64
    b.ne failed
    ldr x0, [x19,#CREADR]
    cbnz x0, failed
    /* Poll for 100 ms without issuing another ITS write. */
    mrs x4, cntvct_el0
    mrs x5, cntfrq_el0
    mov x6, #10
    udiv x5, x5, x6
    add x4, x4, x5
1:  ldr w0, [x19]
    tbnz w0, #31, 2f
    mrs x5, cntvct_el0
    cmp x5, x4
    b.lo 1b
2:  read_state no_quiescence
    /* Do not enable the ITS unless it reports Quiescent. */
    ldr w0, [x19]
    tbnz w0, #0, failed
    tbz w0, #31, skip_enable
    mov w0, #1
    str w0, [x19]
    dsb sy
    ldr w0, [x19]
    tbz w0, #0, failed
    /* Verify CTLR did not run MAPC. */
    ldrh w0, [x21]
    mov w1, #0xffff
    cmp w0, w1
    b.ne failed
    /* Wait up to 100 ms for the two commands without another write. */
    mrs x4, cntvct_el0
    mrs x5, cntfrq_el0
    mov x6, #10
    udiv x5, x5, x6
    add x4, x4, x5
wait_read:
    ldr x0, [x19,#CREADR]
    cmp x0, #64
    b.eq 3f
    mrs x5, cntvct_el0
    cmp x5, x4
    b.lo wait_read
    cmp x0, #64
    b.eq 3f
    cbnz x0, failed
    print no_progress
    mov x0, #64
    str x0, [x19,#CWRITER]
    dsb sy
    ldr x0, [x19,#CREADR]
    cmp x0, #64
    b.ne failed
    print after_kick
    end_test
3:  ldrh w0, [x21]
    cbnz w0, failed
    print enabled_progress
    /* Enabled CWRITER must still handle a MAPC without polling CREADR. */
    mov x0, #9
    stp x0, xzr, [x20, #64]
    stp xzr, xzr, [x20, #80]
    add x1, x20, #64
    dc cvac, x1
    dsb sy
    mov x0, #96
    str x0, [x19, #CWRITER]
    dsb sy
    ldrh w0, [x21]
    mov w1, #0xffff
    cmp w0, w1
    b.ne failed
    ldr w0, [x19, #CREADR]
    cmp w0, #96
    b.ne failed
    print normal_progress
    end_test
skip_enable:
    print skipped
    end_test
failed:
    print failmsg
    end_test
.macro msg lab, txt:vararg
\lab: .ascii \txt
.set \lab\()_len, .-\lab
.endm
msg normal_progress,"PASS: deferred MAPC, then CWRITER without polling, CREADR=96\n"
msg initial,"BEFORE POST: Enabled=0 Quiescent=1\n"
msg no_quiescence,"DISABLED: pending queue R=0 W=64; Quiescent still 0 after poll\n"
msg quiescent,"DISABLED: pending queue R=0 W=64; Quiescent=1\n"
msg no_progress,"ENABLED: CREADR still 0 after 100 ms\n"
msg after_kick,"CWRITER kick: CREADR=64\n"
msg enabled_progress,"ENABLED: CREADR=64 without a CWRITER kick\n"
msg skipped,"SKIP: no enable attempted with Quiescent=0\n"
msg failmsg,"FAIL: unexpected queue state\n"
.balign 65536
cmdq: .space 4096
.balign 65536
device_table: .space 4096
.balign 65536
coll_table: .space 4096
image_end:
