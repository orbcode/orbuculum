/*
 * Assembly parts of the orbmortem flow test image.
 *
 * These are the flow constructs a compiler cannot be relied upon to generate on demand.
 * None of them are instrumented; they call the C markers m0()..m7() to show the path taken.
 */

    .syntax unified
    .cpu cortex-m7
    .thumb

    .equ CALL_LOG_MAX, 4096

/* Trace ports have finite bandwidth, and not every ETM can stall the core when it cannot keep up. */
/* Function calls make a lot of trace when every branch destination is being reported, so waste a */
/* bit of time (without making any trace) on the way into and out of every function.              */
    .macro SLOWDOWN
    mov     r3, #-1
    movs    r2, #1
    .rept 8
    udiv    r12, r3, r2
    .endr
    .endm

    .text

/* ---------------------------------------------------------------------------------------------- */
/* Function entry hook, r0 = function entered. calllog_store is the instant the entry is recorded. */
/* ---------------------------------------------------------------------------------------------- */
    .global __cyg_profile_func_enter
    .global calllog_store
    .thumb_func
    .type __cyg_profile_func_enter, %function
__cyg_profile_func_enter:
    SLOWDOWN
    mrs     r2, primask
    cpsid   i
    ldr     r3, =callLogCount
    ldr     r1, [r3]
    cmp     r1, #CALL_LOG_MAX
    bhs     1f
    ldr     r12, =callLog
calllog_store:
    str     r0, [r12, r1, lsl #2]
    adds    r1, #1
    str     r1, [r3]
1:  msr     primask, r2
    bx      lr
    .size __cyg_profile_func_enter, . - __cyg_profile_func_enter

    .global __cyg_profile_func_exit
    .thumb_func
    .type __cyg_profile_func_exit, %function
__cyg_profile_func_exit:
    SLOWDOWN
    bx      lr
    .size __cyg_profile_func_exit, . - __cyg_profile_func_exit

    .ltorg

/* ---------------------------------------------------------------------------------------------- */
/* cbz / cbnz, both taken and not taken                                                           */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_cbz
    .thumb_func
    .type asm_cbz, %function
asm_cbz:
    push    {r4, lr}
    mov     r4, r0
    cbz     r4, 1f
    bl      m0
1:  cbnz    r4, 2f
    bl      m1
2:  mov     r0, r4
    pop     {r4, pc}
    .size asm_cbz, . - asm_cbz

/* ---------------------------------------------------------------------------------------------- */
/* IT blocks with no branches in them, these must not disturb the flow                            */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_it
    .thumb_func
    .type asm_it, %function
asm_it:
    cmp     r0, #0
    ite     eq
    moveq   r0, #7
    movne   r0, #9
    cmp     r0, #7
    itttt   eq
    addeq   r0, #1
    addeq   r0, #1
    addeq   r0, #1
    addeq   r0, #1
    bx      lr
    .size asm_it, . - asm_it

/* ---------------------------------------------------------------------------------------------- */
/* Conditional return and conditional call inside IT blocks                                       */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_condret
    .thumb_func
    .type asm_condret, %function
asm_condret:
    cmp     r0, #0
    it      eq
    bxeq    lr
    push    {r4, lr}
    mov     r4, r0
    cmp     r4, #1
    it      eq
    bleq    m2
    cmp     r4, #2
    it      eq
    bleq    m3
    pop     {r4, pc}
    .size asm_condret, . - asm_condret

/* ---------------------------------------------------------------------------------------------- */
/* Tail call; the callee returns straight to our caller                                           */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_tailcall
    .thumb_func
    .type asm_tailcall, %function
asm_tailcall:
    b       m5
    .size asm_tailcall, . - asm_tailcall

/* ---------------------------------------------------------------------------------------------- */
/* Assorted ways of getting back out of a function                                                */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_ldrpc
    .thumb_func
    .type asm_ldrpc, %function
asm_ldrpc:
    str     lr, [sp, #-4]!
    bl      m6
    ldr     pc, [sp], #4
    .size asm_ldrpc, . - asm_ldrpc

    .global asm_movpc
    .thumb_func
    .type asm_movpc, %function
asm_movpc:
    push    {r4, lr}
    bl      m7
    pop     {r4, lr}
    mov     pc, lr
    .size asm_movpc, . - asm_movpc

    .global asm_popmulti
    .thumb_func
    .type asm_popmulti, %function
asm_popmulti:
    push    {r4, r5, r6, r7, lr}
    bl      m0
    bl      m1
    pop     {r4, r5, r6, r7, pc}
    .size asm_popmulti, . - asm_popmulti

/* ---------------------------------------------------------------------------------------------- */
/* Indirect call and indirect jump through a register                                             */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_blxreg
    .thumb_func
    .type asm_blxreg, %function
asm_blxreg:
    push    {r4, lr}
    mov     r4, r0
    blx     r4
    blx     r4
    pop     {r4, pc}
    .size asm_blxreg, . - asm_blxreg

    .global asm_bxreg
    .thumb_func
    .type asm_bxreg, %function
asm_bxreg:
    push    {r4, lr}
    adr     r4, 1f
    orr     r4, #1
    bx      r4
    bl      m7                      /* Never executed */
    .balign 4
1:  bl      m2
    pop     {r4, pc}
    .size asm_bxreg, . - asm_bxreg

/* ---------------------------------------------------------------------------------------------- */
/* Table branches                                                                                 */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_tbb
    .thumb_func
    .type asm_tbb, %function
asm_tbb:
    push    {r4, lr}
    tbb     [pc, r0]
1:  .byte   (2f - 1b) / 2
    .byte   (3f - 1b) / 2
    .byte   (4f - 1b) / 2
    .byte   (5f - 1b) / 2
2:  bl      m0
    b       6f
3:  bl      m1
    b       6f
4:  bl      m2
    b       6f
5:  bl      m3
6:  pop     {r4, pc}
    .size asm_tbb, . - asm_tbb

    .global asm_tbh
    .thumb_func
    .type asm_tbh, %function
asm_tbh:
    push    {r4, lr}
    tbh     [pc, r0, lsl #1]
1:  .short  (2f - 1b) / 2
    .short  (3f - 1b) / 2
    .short  (4f - 1b) / 2
    .short  (5f - 1b) / 2
2:  bl      m4
    b       6f
3:  bl      m5
    b       6f
4:  bl      m6
    b       6f
5:  bl      m7
6:  pop     {r4, pc}
    .size asm_tbh, . - asm_tbh

/* ---------------------------------------------------------------------------------------------- */
/* Barriers and friends that are not, or may not be, flow changes                                 */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_isb
    .thumb_func
    .type asm_isb, %function
asm_isb:
    push    {r4, lr}
    isb
    bl      m1
    dsb
    isb
    dmb
    bl      m2
    pop     {r4, pc}
    .size asm_isb, . - asm_isb

/* ---------------------------------------------------------------------------------------------- */
/* A long run with no flow changes at all, then wide (32-bit) conditional branches                */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_longrun
    .thumb_func
    .type asm_longrun, %function
asm_longrun:
    .rept 100
    adds    r0, #1
    add.w   r1, r0, r0, lsl #2
    .endr
    bx      lr
    .size asm_longrun, . - asm_longrun

    .global asm_wide
    .thumb_func
    .type asm_wide, %function
asm_wide:
    push    {r4, lr}
    mov     r4, r0
1:  cmp     r4, #0
    beq.w   2f
    bl      m3
    subs    r4, #1
    b.w     1b
2:  pop     {r4, pc}
    .size asm_wide, . - asm_wide
