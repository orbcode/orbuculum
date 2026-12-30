/* Loader test image: assembly with no debug information. One function with everything said about it, */
/* one that has no size, and a label inside it that is not a function at all.                         */

    .syntax unified
    .thumb
    .text

    .global bare_sized
    .thumb_func
    .type bare_sized, %function
bare_sized:
    adds    r0, #1
    bx      lr
    .size bare_sized, . - bare_sized

    .global bare_unsized
    .thumb_func
    .type bare_unsized, %function
bare_unsized:
    adds    r0, #2
not_a_function:
    adds    r0, #3
    bx      lr

    .global bare_alias
    .weak   bare_weak
    .thumb_func
    .type bare_alias, %function
    .thumb_func
    .type bare_weak, %function
bare_weak:
bare_alias:
    adds    r0, #4
    bx      lr
    .size bare_alias, . - bare_alias
    .size bare_weak, . - bare_weak
