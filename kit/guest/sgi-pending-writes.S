/* SPDX-License-Identifier: GPL-2.0-only */
#include "arm-gic-test.h"

boot:
    init_cpu
    mov w0, #1
    str w0, [x19]
    mov w6, #0x60               /* SGIs 5 and 6 */
    str w6, [x19, #0x180]
    mov w0, #5
    movk w0, #0x0200, lsl #16   /* SGIR to the calling CPU */
    str w0, [x19, #0xf00]
    dsb sy
    mov w0, #0x40
    str w0, [x19, #0x200]       /* ISPENDR0 cannot generate SGI 6. */
    mov w0, #0x20
    str w0, [x19, #0x280]       /* ICPENDR0 cannot discard SGI 5. */
    dsb sy
    str w6, [x19, #0x100]
    dsb sy
    ack 5
    eoi
    ldr w4, [x20, #12]
    and w5, w4, #0x3ff
    cmp w5, #1023
    b.eq done
    eoi
    b failed
done:
    print passed
    end_test
failed:
    print failure
    end_test
passed: .ascii "PASS: ordinary pending writes preserve GICv2 SGIs\n"
.set passed_len, . - passed
failure: .ascii "FAIL: incorrect GICv2 SGIs after ordinary pending writes\n"
.set failure_len, . - failure
image_end:
