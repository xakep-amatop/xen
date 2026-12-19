#include "arm-gic-test.h"
boot:
    init_cpu
    mov w0, #1
    str w0, [x19]
    mov w6, #0x80000000
    orr w6, w6, #0x40
    str w6, [x19, #0x100]
    dsb sy
    str w6, [x19, #0x200]
    dsb sy
    ack 31
    eoi
    mov w0, #1
    strb w0, [x19, #(0x800+224)]
    str w0, [x19, #0x11c]
    dsb sy
    str w0, [x19, #0x21c]
    dsb sy
    ack 224
    eoi
    ldr w4, [x20, #12]
    cmp w4, #1023
    b.ne failed
    print passed
    end_test
failed:
    print failure
    end_test
passed: .ascii "PASS: mixed GICv2 request delivered PPI 31 and SPI 224 only\n"
.set passed_len, .-passed
failure: .ascii "FAIL: GICv2 mixed word or later bank\n"
.set failure_len, .-failure
image_end:
