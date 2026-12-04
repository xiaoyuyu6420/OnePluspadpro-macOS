.Lentry:
    // The bound tablet loses the inherited display as CESTA releases these
    // three camera clocks. Keep their existing references through handoff.
    adr x8, . + (0x35818 - 0x1ff00)
    ldr x8, [x8]
    and x9, x1, #0xffff0000
    cmp x9, #0x10, lsl #12
    b.ne .Loriginal
    ldr w9, [x8, #0x28]
    uxth w10, w1
    cmp w10, w9
    b.hs .Loriginal
    ldr x8, [x8, #0x20]
    mov w9, #0x68
    madd x8, x10, x9, x8
    ldr x9, [x8, #0x18]
    adr x10, .Lclocks
    adr x11, .Lclocks_end
.Lnext:
    ldr w12, [x10], #4
    cmp x9, x12
    b.eq .Lkeep
    cmp x10, x11
    b.lo .Lnext
.Loriginal:
    b .Lentry + (0x4034 - 0x1ff00)
.Lkeep:
    mov w0, wzr
    ret

.Lclocks:
    .word 0x0adf3318, 0x0adf3314, 0x00126004
.Lclocks_end:
