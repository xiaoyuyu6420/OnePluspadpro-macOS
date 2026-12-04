// The caller saves the original arguments and return address around the
// stock clock operation. Sample one fresh frame of the inherited DPU mixer.
.Lsample:
    stp x8, x9, [sp, #-64]!
    stp x10, x11, [sp, #16]
    stp x12, x13, [sp, #32]
    mrs x8, nzcv
    str x8, [sp, #48]
    movz w8, #0x3000
    movk w8, #0x81cf, lsl #16
    ldr w9, [x8]
    cmp w9, #168
    b.hs .Ldone
    add w10, w9, #1
    str w10, [x8]
    add x8, x8, #16
    mov w10, #24
    madd x8, x9, x10, x8
    adr x10, .Lsample - 0x1fd00
    ldr x11, [sp, #88]
    sub x11, x11, x10
    sub w11, w11, #4
    str w11, [x8]
    ldp x11, x12, [sp, #64]
    sub w11, w11, w10
    sub w12, w12, w10
    stp w11, w12, [x8, #4]
    movz w10, #0x9004
    movk w10, #0x0af0, lsl #16
    ldr w11, [x10]
    str w11, [x8, #12]
    tbz w11, #16, .Ldone
    tbnz w11, #15, .Ldone
    movz w10, #0x5310
    movk w10, #0x0ae4, lsl #16
    ldr w11, [x10]
    tbnz w11, #8, .Ldone
    mov w12, #0x400
    str w12, [x10]
    dsb sy
    mov w12, #0x101
    orr w12, w12, #0x80000000
    str w12, [x10]
    dsb sy
    mrs x12, cntfrq_el0
    mrs x13, cntpct_el0
    add x12, x13, x12, lsr #4
.Lwait:
    ldr w9, [x10]
    tbnz w9, #9, .Lresult
    mrs x13, cntpct_el0
    cmp x13, x12
    b.lo .Lwait
.Lresult:
    ldr w12, [x10, #4]
    stp w9, w12, [x8, #16]
    str w11, [x10]
    dsb sy
.Ldone:
    ldr x8, [sp, #48]
    msr nzcv, x8
    ldp x12, x13, [sp, #32]
    ldp x10, x11, [sp, #16]
    ldp x8, x9, [sp], #64
    ret
