ENTRY(_start)

SECTIONS {
    /DISCARD/ : { *(.comment) *(.note.*) *(.ARM.exidx*) *(.ARM.attributes) }
    . = 0x80100000;
    .init : { *(.init) *(.init.*) }
    .text : { *(.text) *(.text.*) }
    .rodata : { *(.rodata) *(.rodata.*) }
    .data : { *(.data) *(.data.*) }
    .bss : { *(.bss) *(.bss.*) *(COMMON) }
}
