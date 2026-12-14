/* PID-1 entry diagnostic for a private diskless guest initfs. */
        .section .rodata
message:
        .ascii "AUTOFS_AXON_RAW_ENTRY\n"
        .set message_len, . - message
console:
        .asciz "/dev/console"
        .section .text
        .global _start
_start:
        mov $257, %eax
        mov $-100, %edi
        lea console(%rip), %rsi
        mov $2, %edx
        xor %r10d, %r10d
        syscall
        test %eax, %eax
        js 2f
        mov %eax, %edi
        jmp 3f
2:      mov $1, %edi
3:
        mov $1, %eax
        lea message(%rip), %rsi
        mov $message_len, %edx
        syscall
        mov $60, %eax
        xor %edi, %edi
        syscall
1:      jmp 1b
        .section .note.GNU-stack,"",@progbits
