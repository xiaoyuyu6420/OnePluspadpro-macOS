// Claim the active stock scanout clocks before the first camera CESTA vote.
// Use the same internal clock client, lookup and reference-counted enable
// operations as the pinned driver's own CESTA initialization (0xa610).
.Lentry:
    stp x29, x30, [sp, #-48]!
    stp x19, x20, [sp, #16]
    adr x19, .Lnames
    adr x20, .Lentry - 0x1fe00
.Lnext:
    ldr w1, [x19], #4
    cbz w1, .Lcontinue
    add x1, x20, x1
    mov w8, #0x58a8
    movk w8, #3, lsl #16
    ldr x0, [x20, x8]
    add x2, sp, #32
    bl .Lentry + (0x47e0 - 0x1fe00)
    cbnz w0, .Lreturn
    mov w8, #0x58a8
    movk w8, #3, lsl #16
    ldr x0, [x20, x8]
    ldr x1, [sp, #32]
    mov w2, wzr
    bl .Lentry + (0x5178 - 0x1fe00)
    cbz w0, .Lnext
.Lreturn:
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #48
    ret
.Lcontinue:
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #48
    b .Lentry + (0xa6f4 - 0x1fe00)
.Lnames:
    // disp_cc_mdss_mdp_clk, gcc_disp_ahb_clk, gcc_disp_hf_axi_clk
    .word 0x13f02, 0x14784, 0x14a4e, 0
