/* x86-64 glibc entry for the diagnostic, without host-specific CRT objects. */
.text
.globl _start
.type _start,@function
_start:
    xorl %ebp, %ebp
    movq %rdx, %r9
    popq %rsi
    movq %rsp, %rdx
    andq $-16, %rsp
    pushq %rax
    pushq %rsp
    xorl %r8d, %r8d
    xorl %ecx, %ecx
    movq $main, %rdi
    call *__libc_start_main@GOTPCREL(%rip)
    hlt
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
