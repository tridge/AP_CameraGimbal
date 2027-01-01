ENTRY(reset_handler)
MEMORY {
    FLASH (rx) : ORIGIN = 0x08000000, LENGTH = 64K
    RAM (rw) : ORIGIN = 0x20000000, LENGTH = 28K
}
SECTIONS {
    .vectors : { KEEP(*(.vectors)) } > FLASH
    .text : { *(.text*) *(.rodata*) . = ALIGN(4); } > FLASH
    .data : {
        _data = .;
        *(.data*)
        . = ALIGN(4);
        _edata = .;
    } > RAM AT> FLASH
    _image = LOADADDR(.data);
    .bss (NOLOAD) : {
        _bss = .;
        *(.bss*) *(COMMON)
        . = ALIGN(4);
        _ebss = .;
    } > RAM AT> RAM
    .retained (NOLOAD) : { *(.retained) } > RAM AT> RAM
    .stack 0x20006000 (NOLOAD) : {
        . += 4096;
        _stack_top = .;
    } > RAM
    /DISCARD/ : { *(.comment) *(.note*) }
}
