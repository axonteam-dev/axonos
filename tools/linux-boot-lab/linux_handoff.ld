OUTPUT_FORMAT(elf32-i386)
ENTRY(linux_boot_entry)
SECTIONS {
    . = 0x100000;
    __bridge_start = .;
    .text : { *(.text.entry) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.*) }
    __bss_start = .;
    .bss : { *(.bss .bss.* COMMON) }
    __bss_end = .;
    . = ALIGN(16);
    . += 32768;
    __stack_top = .;
    . = ALIGN(4096);
    __bridge_end = .;
    ASSERT(__bridge_end <= 0x1000000, "experimental bridge too large")
    /DISCARD/ : { *(.eh_frame*) *(.comment) *(.note*) }
}
