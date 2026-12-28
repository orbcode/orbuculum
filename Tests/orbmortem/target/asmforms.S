/*
 * Further assembly parts of the orbmortem flow test image.
 *
 * Between this and asmflow.S there is at least one of every T32 instruction form that an ETM treats as a
 * branch (ETMv4 specification, Appendix F), taken and not taken where that is possible, plus the ways of
 * moving between contexts that a trace decoder has to follow. As with asmflow.S nothing here is
 * instrumented; the C markers m0()..m7() are called to leave evidence of the path taken.
 */

    .syntax unified
    .cpu cortex-m7
    .thumb

    .text

/* ---------------------------------------------------------------------------------------------- */
/* Every conditional branch, in both widths. r0 = flags (NZCVQ in the top bits), returns the      */
/* number that were not taken.                                                                    */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_bcc
    .thumb_func
    .type asm_bcc, %function
asm_bcc:
    push    {r4, lr}
    movs    r4, #0
    msr     apsr_nzcvq, r0
    .irp    cc, eq, ne, cs, cc, mi, pl, vs, vc, hi, ls, ge, lt, gt, le
    b\cc\().n 1f
    add.w   r4, r4, #1
1:
    b\cc\().w 1f
    add.w   r4, r4, #1
1:
    .endr
    mov     r0, r4
    pop     {r4, pc}
    .size asm_bcc, . - asm_bcc

/* ---------------------------------------------------------------------------------------------- */
/* Calls and jumps to and from somewhere a long way away, so the addresses cannot be compressed   */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_far
    .thumb_func
    .type asm_far, %function
asm_far:
    push    {r4, lr}
    bl      far_func
    b.w     far_hop
    .global far_hop_back
    .thumb_func
far_hop_back:
    ldr     r4, =far_func
    blx     r4
    pop     {r4, pc}
    .size asm_far, . - asm_far

    .ltorg

    .section .far, "ax", %progbits

    .global far_func
    .thumb_func
    .type far_func, %function
far_func:
    push    {r4, lr}
    bl      m0
    pop     {r4, pc}
    .size far_func, . - far_func

    .global far_hop
    .thumb_func
    .type far_hop, %function
far_hop:
    nop
    b.w     far_hop_back
    .size far_hop, . - far_hop

    .text

/* ---------------------------------------------------------------------------------------------- */
/* Arithmetic on, and moves to, the program counter. r0 = 0..2                                    */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_addpc
    .thumb_func
    .type asm_addpc, %function
asm_addpc:
    push    {r4, lr}
    lsls    r0, r0, #2
    add     pc, r0                  /* pc reads as this instruction + 4 */
    nop
    b.w     1f
    b.w     2f
    b.w     3f
1:  bl      m0
    b       4f
2:  bl      m1
    b       4f
3:  bl      m2
4:  adr.w   r0, 5f
    mov     pc, r0                  /* Not a return, and no interworking */
    bl      m7                      /* Never executed */
5:  pop     {r4, pc}
    .size asm_addpc, . - asm_addpc

/* ---------------------------------------------------------------------------------------------- */
/* Loads of the program counter from more than one register at a time                             */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_popw
    .thumb_func
    .type asm_popw, %function
asm_popw:
    push    {r4, r5, r6, r7, r8, r9, lr}
    bl      m3
    pop     {r4, r5, r6, r7, r8, r9, pc}
    .size asm_popw, . - asm_popw

    .global asm_ldm
    .thumb_func
    .type asm_ldm, %function
asm_ldm:
    push    {r4, lr}
    bl      m4
    ldr     r4, [sp]
    ldr     r1, [sp, #4]
    add     sp, #8
    ldr     r0, =ldmScratch
    str     r4, [r0]
    str     r1, [r0, #4]
    ldmia   r0!, {r4, pc}
    .size asm_ldm, . - asm_ldm

    .global asm_ldmdb
    .thumb_func
    .type asm_ldmdb, %function
asm_ldmdb:
    push    {r4, lr}
    bl      m5
    ldr     r4, [sp]
    ldr     r1, [sp, #4]
    add     sp, #8
    ldr     r0, =ldmScratch
    str     r4, [r0]
    str     r1, [r0, #4]
    adds    r0, #8
    ldmdb   r0, {r4, pc}
    .size asm_ldmdb, . - asm_ldmdb

    .ltorg

/* ---------------------------------------------------------------------------------------------- */
/* Every addressing mode of a single register load to the program counter                         */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_ldrforms
    .thumb_func
    .type asm_ldrforms, %function
asm_ldrforms:
    push    {r4, r5, r6, lr}
    adr.w   r5, ldrtab
    ldr     pc, ldrtab              /* literal */
ldr0:
    bl      m0
    ldr     pc, [r5, #4]            /* positive immediate */
ldr1:
    bl      m1
    add     r6, r5, #12
    ldr     pc, [r6, #-4]           /* negative immediate */
ldr2:
    bl      m2
    mov     r6, r5
    ldr     pc, [r6, #12]!          /* pre-indexed */
ldr3:
    bl      m3
    add     r6, r5, #16
    ldr     pc, [r6], #4            /* post-indexed */
ldr4:
    bl      m4
    movs    r4, #5
    ldr     pc, [r5, r4, lsl #2]    /* register */
    bl      m7                      /* Never executed */
ldr5:
    pop     {r4, r5, r6, pc}
    .balign 4
ldrtab:
    .word   ldr0 + 1, ldr1 + 1, ldr2 + 1, ldr3 + 1, ldr4 + 1, ldr5 + 1
    .size asm_ldrforms, . - asm_ldrforms

/* ---------------------------------------------------------------------------------------------- */
/* Table branches whose table is not where the program counter is. r0 = 0..1                      */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_tbreg
    .thumb_func
    .type asm_tbreg, %function
asm_tbreg:
    push    {r4, r5, r6, lr}
    mov     r4, r0
    adr.w   r5, tbrb
    tbb     [r5, r4]
tbr0:
    bl      m5
    b       tbr2
tbr1:
    bl      m6
tbr2:
    adr.w   r5, tbrh
    tbh     [r5, r4, lsl #1]
tbr3:
    bl      m7
    b       tbr5
tbr4:
    bl      m0
tbr5:
    pop     {r4, r5, r6, pc}
tbrb:
    .byte   (tbr0 - tbr0) / 2
    .byte   (tbr1 - tbr0) / 2
    .balign 2
tbrh:
    .short  (tbr3 - tbr3) / 2
    .short  (tbr4 - tbr3) / 2
    .size asm_tbreg, . - asm_tbreg

/* ---------------------------------------------------------------------------------------------- */
/* Hints. The waits here do not wait; the event register is set first.                            */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_hints
    .thumb_func
    .type asm_hints, %function
asm_hints:
    push    {r4, lr}
    sev
    wfe
    bl      m1
    sev.w
    wfe.w
    nop.w
    yield
    yield.w
    clrex
    bl      m2
    pop     {r4, pc}
    .size asm_hints, . - asm_hints

/* Wide wait for interrupt; there needs to be one on the way */
    .global asm_wfiw
    .thumb_func
    .type asm_wfiw, %function
asm_wfiw:
    wfi.w
    bx      lr
    .size asm_wfiw, . - asm_wfiw

/* ---------------------------------------------------------------------------------------------- */
/* Every kind of branch as the conditional last instruction of an IT block. r0 = 0..7             */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_itbr
    .thumb_func
    .type asm_itbr, %function
asm_itbr:
    push    {r4, r5, r6, lr}
    mov     r4, r0
    cmp     r4, #0
    itt     eq
    addeq   r5, r4, #1
    beq     1f                      /* Narrow unconditional encoding, made conditional by the IT */
    bl      m0
1:  cmp     r4, #1
    it      eq
    beq.w   2f                      /* Wide unconditional encoding */
    bl      m1
2:  ldr     r5, =m2
    cmp     r4, #2
    it      eq
    blxeq   r5
    adr.w   r5, 3f
    orr     r5, r5, #1
    cmp     r4, #1
    it      ne
    bxne    r5
    bl      m4
3:  adr.w   r5, itbt
    movs    r6, #0
    cmp     r4, #6
    it      eq
    tbbeq   [r5, r6]
itb0:
    bl      m5
itb1:
    cmp     r4, #3
    it      eq
    popeq   {r4, r5, r6, pc}
    cmp     r4, #4
    itt     eq
    popeq   {r4, r5, r6, lr}
    moveq   pc, lr
    cmp     r4, #5
    itt     eq
    popeq   {r4, r5, r6}
    ldreq   pc, [sp], #4
    cmp     r4, #7
    ite     ne
    movne   r0, #0
    ldmeq   sp!, {r4, r5, r6, pc}
    bl      m6
    pop     {r4, r5, r6, pc}
itbt:
    .byte   (itb1 - itb0) / 2
    .balign 2
    .size asm_itbr, . - asm_itbr

    .ltorg

/* ---------------------------------------------------------------------------------------------- */
/* A long run with no flow changes that ends in an exception, rather than in a branch             */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_longsvc
    .thumb_func
    .type asm_longsvc, %function
asm_longsvc:
    .rept 150
    add.w   r1, r0, r0, lsl #2
    .endr
    svc     3
    bx      lr
    .size asm_longsvc, . - asm_longsvc

/* ---------------------------------------------------------------------------------------------- */
/* Return that skips two levels of call (as longjmp does), leaving stale return addresses behind  */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_nonlocal
    .thumb_func
    .type asm_nonlocal, %function
asm_nonlocal:
    push    {r4, r5, r6, r7, lr}
    sub     sp, #4
    mov     r4, sp
    adr.w   r5, 9f
    orr     r5, r5, #1
    bl      nl1
    bl      m7                      /* Never executed */
9:  bl      m0
    add     sp, #4
    pop     {r4, r5, r6, r7, pc}
    .size asm_nonlocal, . - asm_nonlocal

    .thumb_func
    .type nl1, %function
nl1:
    push    {r6, lr}
    bl      nl2
    pop     {r6, pc}
    .size nl1, . - nl1

    .thumb_func
    .type nl2, %function
nl2:
    push    {r6, lr}
    bl      m1
    mov     sp, r4
    bx      r5
    .size nl2, . - nl2

/* ---------------------------------------------------------------------------------------------- */
/* Calls that are not made with a branch-and-link, so that the return is not a matched one, and a */
/* branch-and-link that is not a call                                                             */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_manualcall
    .thumb_func
    .type asm_manualcall, %function
asm_manualcall:
    push    {r4, lr}
    ldr     r4, =m2
    adr.w   r3, 1f
    orr     r3, r3, #1
    mov     lr, r3
    bx      r4
1:  bl      2f                      /* Position independent code does this to find out where it is */
2:  ldr     r4, =m3
    adr.w   lr, 3f + 1
    mov     pc, r4
3:  pop     {r4, pc}
    .size asm_manualcall, . - asm_manualcall

    .ltorg

/* ---------------------------------------------------------------------------------------------- */
/* Code with no function symbol and no debug information                                          */
/* ---------------------------------------------------------------------------------------------- */
    .global asm_anon
    .thumb_func
    .type asm_anon, %function
asm_anon:
    b       anon_body
    .size asm_anon, . - asm_anon

    .balign 4
    .word   0xDEADBEEF, 0xE7FDE7FD   /* Something in the way that is not code */
anon_body:
    push    {r4, lr}
    movs    r4, #3
1:  bl      m4
    subs    r4, #1
    bne     1b
    pop     {r4, pc}

/* ---------------------------------------------------------------------------------------------- */
/* Faults. The handler steps over whatever caused the fault (see faultFix) and leaves a marker.   */
/* ---------------------------------------------------------------------------------------------- */
    .macro FAULTHANDLER name, marker
    .global \name
    .thumb_func
    .type \name, %function
\name:
    tst     lr, #4
    ite     eq
    mrseq   r0, msp
    mrsne   r0, psp
    push    {r4, lr}
    bl      faultFix
    bl      \marker
    pop     {r4, pc}
    .size \name, . - \name
    .endm

    FAULTHANDLER HardFault_Handler, m0
    FAULTHANDLER MemManage_Handler, m1
    FAULTHANDLER BusFault_Handler, m2
    FAULTHANDLER UsageFault_Handler, m3

/* An undefined instruction, of each width */
    .global asm_udf
    .thumb_func
    .type asm_udf, %function
asm_udf:
    udf     #1
    nop
    udf.w   #2
    bx      lr
    .size asm_udf, . - asm_udf

/* ---------------------------------------------------------------------------------------------- */
/* Two threads on the process stack, with a context switch between them. Exceptions taken from    */
/* one thread return into the other.  r0, r1 = tops of the two stacks                             */
/* ---------------------------------------------------------------------------------------------- */
    .equ NVIC_ISPR0, 0xE000E200
    .equ CTXSW_IRQ, 6

    .global asm_threads
    .thumb_func
    .type asm_threads, %function
asm_threads:
    push    {r4, r5, r6, r7, r8, r9, r10, r11, lr}

    /* An exception frame for the second thread to be started from */
    sub     r1, #32
    ldr     r2, =thread_b
    bic     r2, r2, #1
    str     r2, [r1, #24]
    mov     r3, #0x01000000
    str     r3, [r1, #28]
    sub     r1, #32
    ldr     r2, =otherPSP
    str     r1, [r2]

    msr     psp, r0
    mrs     r2, control
    orr     r2, r2, #2
    msr     control, r2
    isb

    bl      m0
    bl      thread_yield
    bl      m2
    svc     4                       /* Stacked on the process stack this time */
    bl      thread_yield
    bl      m4

    mrs     r2, control
    bic     r2, r2, #2
    msr     control, r2
    isb
    pop     {r4, r5, r6, r7, r8, r9, r10, r11, pc}
    .size asm_threads, . - asm_threads

    .thumb_func
    .type thread_b, %function
thread_b:
    bl      m1
    bl      thread_yield
    bl      m3
    udf     #3                      /* Fault with the process stack in use */
    bl      thread_yield
    b       .
    .size thread_b, . - thread_b

    .thumb_func
    .type thread_yield, %function
thread_yield:
    ldr     r0, =NVIC_ISPR0
    movs    r1, #(1 << CTXSW_IRQ)
    str     r1, [r0]
    dsb
    isb
    nop
    nop
    bx      lr
    .size thread_yield, . - thread_yield

    .global CtxSw_Handler
    .thumb_func
    .type CtxSw_Handler, %function
CtxSw_Handler:
    mrs     r0, psp
    stmdb   r0!, {r4, r5, r6, r7, r8, r9, r10, r11}
    ldr     r2, =otherPSP
    ldr     r1, [r2]
    str     r0, [r2]
    ldmia   r1!, {r4, r5, r6, r7, r8, r9, r10, r11}
    msr     psp, r1
    bx      lr
    .size CtxSw_Handler, . - CtxSw_Handler

    .ltorg

    .bss
    .balign 4
    .global ldmScratch
ldmScratch:
    .space  8
    .global otherPSP
otherPSP:
    .space  4

/* ---------------------------------------------------------------------------------------------- */
/* Position independent code that gets copied to, and run from, somewhere the image has nothing.  */
/* r0 = function to call                                                                          */
/* ---------------------------------------------------------------------------------------------- */
    .text
    .balign 4
    .global ramcode_start
    .global ramcode_end
ramcode_start:
    push    {r4, r5, r6, lr}
    mov     r5, r0
    movs    r4, #3
1:  blx     r5
    subs    r4, #1
    bne     1b
    pop     {r4, r5, r6, pc}
    .balign 4
ramcode_end:
