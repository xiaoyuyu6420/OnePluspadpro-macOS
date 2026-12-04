.Lentry:
    stp x29, x30, [sp, #-32]!
    str x1, [sp, #16]
    movz w8, #0x9000
    movk w8, #0x0af0, lsl #16
    ldr w9, [x8]
    str w9, [sp, #24]
    bl .Lentry + (0x4034 - 0x1ff00)

    movz w8, #0x3200
    movk w8, #0x81cf, lsl #16
    ldr w9, [x8]
    cmp w9, #128
    b.hs .Lreturn
    add x10, x8, #16
    add x10, x10, x9, lsl #4
    ldr x11, [sp, #16]
    ldr w12, [sp, #24]
    stp w11, w12, [x10]

    movz w13, #0x9000
    movk w13, #0x0af0, lsl #16
    ldr w13, [x13]
    str w13, [x10, #8]
    str wzr, [x10, #12]
    and x12, x11, #0xffff0000
    cmp x12, #0x10, lsl #12
    b.ne .Lpublish
    adr x12, .Lentry + (0x35818 - 0x1ff00)
    ldr x12, [x12]
    ldr w13, [x12, #0x28]
    uxth w11, w11
    cmp w11, w13
    b.hs .Lpublish
    ldr x12, [x12, #0x20]
    mov w13, #0x68
    madd x12, x11, x13, x12
    ldr w13, [x12, #0x18]
    str w13, [x10, #12]
.Lpublish:
    add w9, w9, #1
    str w9, [x8]
.Lreturn:
    ldp x29, x30, [sp], #32
    ret
