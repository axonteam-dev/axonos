OUTPUT_FORMAT(elf32-i386)
ENTRY(linux_boot_entry)
PHDRS {
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}
SECTIONS {
    . = 0x100000;
    .text : { *(.text.entry) *(.text .text.*) } :text
    .rodata : { *(.rodata .rodata.*) } :text
    . = ALIGN(4096);
    .data : { *(.data .data.*) } :data
    __bss_start = .;
    .bss : { *(.bss .bss.* COMMON) } :data
    __bss_end = .;
    . = ALIGN(16);
    . += 16384;
    __stack_top = .;
    ASSERT(__stack_top <= 0x120000, "linux probe exceeds init_size")
    /DISCARD/ : { *(.eh_frame*) *(.comment) *(.note*) }
}
