/* AxonOS' supported Linux 6.6 x86-64 module layout profile. */
        .section .modinfo,"a",@progbits
        .asciz "vermagic=6.6.0-axonos SMP preempt mod_unload"
        .asciz "license=GPL"
        .asciz "name=autofs4"
        .asciz "description=AxonOS direct-v5 autofs registration"

        .section .gnu.linkonce.this_module,"aw",@progbits
        .balign 8
        .globl __this_module
        .type __this_module,@object
__this_module:
        .zero 0x138
        .quad axon_autofs4_module_init
        .zero 1152 - 0x138 - 8
        .size __this_module, . - __this_module
        .section .note.GNU-stack,"",@progbits
