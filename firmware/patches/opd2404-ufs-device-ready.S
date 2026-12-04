// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 receives fixed NOT READY 04/02 on its first device-WLUN TUR.
// Run the stock ACTIVE transition once and return the real result of a new TUR.
// This is entered only at the stock WLUN 0xd0 open call site.
.text

.macro TraceStatusReset error_delay=3
    // Encode success or failure before resetting through the stock PSCI conduit.
    mov w9, #\error_delay
    cmp w0, #0
    csel w9, wzr, w9, eq
    mrs x10, cntfrq_el0
    mrs x11, cntpct_el0
    madd x10, x9, x10, x11
1:  mrs x11, cntpct_el0
    cmp x11, x10
    b.lo 1b
    dsb sy
    movz w0, #9
    movk w0, #0x8400, lsl #16
    smc #0
2:  wfe
    b 2b
.endm

.Lstart:
    stp x29, x30, [sp, #-48]!
    stp x19, x20, [sp, #16]
    mov x29, sp
    mov x19, x0
    ldr x20, [x19]
    cbz x20, .Lcheck_ready

    // Invalidate old sense fields before the stock routine saves fresh sense.
    strb wzr, [x20, #0x478]
    strh wzr, [x20, #0x484]
.Lcheck_ready:
    bl .Lstart + (0xb97c - 0x1d800)
    cmn w0, #5
    b.ne .Lreturn
    cbz x20, .Lreturn
    ldrb w8, [x20, #0x478]
    and w8, w8, #0x7f
    cmp w8, #0x70
    b.ne .Lreturn
    ldrb w8, [x20, #0x47a]
    and w8, w8, #0xf
    cmp w8, #2
    b.ne .Lreturn
    ldrb w8, [x20, #0x47f]
    cmp w8, #6
    b.lo .Lreturn
    ldrb w8, [x20, #0x484]
    cmp w8, #4
    b.ne .Lreturn
    ldrb w8, [x20, #0x485]
    cmp w8, #2
    b.ne .Lreturn

    mov x0, x19
    mov w1, #1                      // UFS device power mode ACTIVE.
    bl .Lstart + (0xbaa8 - 0x1d800) // Stock START STOP UNIT helper.
.ifdef PAD_TRACE_ACTIVE_RETURN
    TraceStatusReset
.endif
    cbnz w0, .Lreturn
    // Match the existing ShengUfs resume delay before retrying a SCSI command.
    mov w0, #50000
    bl .Lstart + (0x183e8 - 0x1d800) // Stock EFI Stall wrapper.
    mov w8, #20
    str w8, [sp, #32]
    mov x0, x19
    bl .Lstart + (0xb97c - 0x1d800)
.Lretry_return:
.ifdef PAD_TRACE_TUR_RETURN
    TraceStatusReset
.endif
.Lreturn:
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #48
    ret

// Redirect the stock TUR helper's UNIT ATTENTION retry at RVA 0xba20.
.org 0x100
    ldr x8, [x29, #8]              // Original caller's saved return address.
    adr x9, .Lretry_return
    cmp x8, x9
    b.ne .Lrepeat_tur

    // The stock TUR frame is 0xc0 bytes. The counter is in the wrapper frame.
    ldr w8, [sp, #0xe0]
    cbz w8, .Ltur_exhausted
    sub w8, w8, #1
    str w8, [sp, #0xe0]
    mov w0, #10000
    bl .Lstart + (0x183e8 - 0x1d800)
.Lrepeat_tur:
    b .Lstart + (0xb9f0 - 0x1d800)
.Ltur_exhausted:
    b .Lstart + (0xba60 - 0x1d800) // Stock device error and unwind path.

.ifdef PAD_TRACE_DESCRIPTOR_RETURN
// Redirect only the original branch after the first device descriptor query.
.org 0x140
    cmp w20, #0xd0
    b.ne .Lother_descriptor_return
    TraceStatusReset 4
.Lother_descriptor_return:
    cbnz w0, .Ldescriptor_error
    b .Lstart + (0xa47c - 0x1d800)
.Ldescriptor_error:
    b .Lstart + (0xa41c - 0x1d800)
.endif
