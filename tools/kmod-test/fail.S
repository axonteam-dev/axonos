/* Loader regression: a module whose init returns -EINVAL. */
        .section .modinfo,"a",@progbits
        .asciz "vermagic=6.6.0-axonos SMP preempt mod_unload"
        .asciz "license=GPL"
        .asciz "name=fail"

        .section .init.text,"ax",@progbits
        .globl init_module
        .type init_module,@function
init_module:
        movl $-22, %eax
        ret

        .section .gnu.linkonce.this_module,"aw",@progbits
        .balign 8
        .globl __this_module
        .type __this_module,@object
__this_module:
        .zero 0x138
        .quad init_module
        .zero 1152 - 0x138 - 8
        .size __this_module, . - __this_module
        .section .note.GNU-stack,"",@progbits
