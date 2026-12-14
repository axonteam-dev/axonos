/* AxonOS' single supported Linux 6.6 x86-64 struct module profile. */
        .section .modinfo,"a",@progbits
        .asciz  "vermagic=6.6.0-axonos SMP preempt mod_unload"
        .asciz  "license=GPL"
        .asciz  "name=axonos_autofs_core"
        .asciz  "description=AxonOS autofs protocol core; does not register a filesystem"

        .section .gnu.linkonce.this_module,"aw",@progbits
        .balign 8
        .globl __this_module
        .type __this_module,@object
__this_module:
        .zero 0x138
        .quad axon_autofs_core_module_init
        .zero 0x470 - 0x138 - 8
        .quad axon_autofs_core_module_exit
        .zero 1152 - 0x470 - 8
        .size __this_module, . - __this_module
        .section .note.GNU-stack,"",@progbits
