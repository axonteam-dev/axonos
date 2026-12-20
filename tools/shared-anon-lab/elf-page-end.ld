ENTRY(_start)
PHDRS {
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}
SECTIONS {
    . = 0x401000;
    .text : { *(.text*) *(.rodata*) } :text
    . = 0x403fe8;
    .data : { *(.data*) } :data
    /DISCARD/ : { *(.note*) *(.eh_frame*) *(.comment*) }
}
