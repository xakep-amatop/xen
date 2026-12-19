/* SPDX-License-Identifier: GPL-2.0-only */
#include "arm-gic-test.h"

#define PPI 31
boot:
    init_cpu
    mov w0, #1
    str w0, [x19]
    mov w6, #(1 << PPI)
    str w6, [x19, #0x100]
    /* No interrupt can be signalled to the guest through this PMR. */
    str wzr, [x20, #4]
    dsb sy
    isb
    str w6, [x19, #0x200]       /* Software-pend the PPI. */
    dsb sy
    str w6, [x19, #0x180]       /* Disable it before unmasking priorities. */
    dsb sy
    ldr w1, [x19, #0x100]
    tbnz w1, #PPI, failed
    mov w0, #0xff
    str w0, [x20, #4]
    dsb sy
    isb
    ldr w4, [x20, #12]
    and w5, w4, #0x3ff
    cmp w5, #1023
    b.ne unexpected

    str w6, [x19, #0x100]
    dsb sy
    ack PPI
    eoi

    /* A software request while active must survive disable and deactivation. */
    str w6, [x19, #0x200]
    dsb sy
    ack PPI
    str w6, [x19, #0x200]
    dsb sy
    str w6, [x19, #0x180]
    dsb sy
    eoi
    ldr w4, [x20, #12]
    and w5, w4, #0x3ff
    cmp w5, #1023
    b.ne unexpected
    str w6, [x19, #0x100]
    dsb sy
    ack PPI
    eoi
    /* Re-enable while still active, then complete the old instance. */
    str w6, [x19, #0x200]
    dsb sy
    ack PPI
    str w6, [x19, #0x200]
    dsb sy
    str w6, [x19, #0x180]
    dsb sy
    str w6, [x19, #0x100]
    dsb sy
    eoi
    ack PPI
    eoi
    print passed
    end_test
unexpected:
    cmp w5, #PPI
    b.ne failed
    eoi
    print disabled_irq
    end_test
failed:
    print failure
    end_test
passed: .ascii "PASS: disabling a banked PPI suppresses delivery until re-enable\n"
.set passed_len, . - passed
disabled_irq: .ascii "FAIL: IAR acknowledged disabled PPI 31\n"
.set disabled_irq_len, . - disabled_irq
failure: .ascii "FAIL: banked PPI disable or replay\n"
.set failure_len, . - failure
image_end:
