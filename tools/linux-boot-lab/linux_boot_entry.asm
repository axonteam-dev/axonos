bits 32
section .text.entry
global linux_boot_entry
extern linux_boot_main
extern __bss_start
extern __bss_end
extern __stack_top
linux_boot_entry:
    cli
    cld
    mov ebx, esi            ; Linux boot protocol: ESI = boot_params physical
    mov edi, __bss_start
    mov ecx, __bss_end
    sub ecx, edi
    xor eax, eax
    rep stosb
    mov esp, __stack_top
    and esp, -16
    sub esp, 12
    push ebx
    call linux_boot_main
.halt:
    cli
    hlt
    jmp .halt
section .note.GNU-stack noalloc noexec nowrite progbits
