bits 32
section .text
global linux_handoff_jump
linux_handoff_jump:
    cli
    mov esi, [esp + 4]       ; Linux boot_params (zeropage)
    mov edx, [esp + 8]       ; validated stub entry
    cld
    jmp edx                  ; stub owns stack and its 32 -> 64 transition
section .note.GNU-stack noalloc noexec nowrite progbits
