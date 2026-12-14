/* Minimal Linux-6.6-shaped .ko used to exercise the in-kernel loader.
 * Assembled directly to ET_REL: as --64 -o hello.ko hello.S
 *
 * The this_module section emulates the Linux 6.6 x86-64 struct module ABI:
 * 1152 bytes with init@0x138 and exit@0x470 filled by modpost.
 */
        .section .modinfo,"a",@progbits
        .asciz  "vermagic=6.6.0-axonos SMP preempt mod_unload"
        .asciz  "license=GPL"
        .asciz  "name=hello"

        .section .rodata,"a",@progbits
msg_init:
        .asciz  "KMOD_TEST: hello init\n"
msg_exit:
        .asciz  "KMOD_TEST: hello cleanup\n"

        .section .init.text,"ax",@progbits
        .globl  init_module
        .type   init_module,@function
init_module:
        leaq    msg_init(%rip), %rdi
        call    printk
        xorl    %eax, %eax
        ret

        .section .exit.text,"ax",@progbits
        .globl  cleanup_module
        .type   cleanup_module,@function
cleanup_module:
        leaq    msg_exit(%rip), %rdi
        call    printk
        ret

        .section .gnu.linkonce.this_module,"aw",@progbits
        .globl  __this_module
        .type   __this_module,@object
__this_module:
        .zero   0x138
        .quad   init_module
        .zero   0x470 - 0x138 - 8
        .quad   cleanup_module
        .zero   1152 - 0x470 - 8
