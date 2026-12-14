bits 32
section .text
global linux_handoff_jump
linux_handoff_jump:
    cli
    mov ebx, [esp + 4]       ; constructed Multiboot2 info
    mov edx, [esp + 8]       ; validated stub entry
    mov eax, 0x36d76289
    cld
    jmp edx                  ; stub owns stack and its 32 -> 64 transition
section .note.GNU-stack noalloc noexec nowrite progbits
