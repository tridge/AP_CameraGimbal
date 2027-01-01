/* SIYI A8 Mini V3 application behind the factory loader 0.2.1. */
ENTRY(reset_handler)
MEMORY
{
    FLASH (rx)  : ORIGIN = 0x08003800, LENGTH = 488K   /* to 0x0807D7FF */
    RAM (rwx)   : ORIGIN = 0x20000000, LENGTH = 0x10400
    /* Inside the RAM that stock uses (to 0x200107C7) and above the loader's RAM. */
    RETAINED (rw) : ORIGIN = 0x20010400, LENGTH = 0x100
    FAULT_STACK (rw) : ORIGIN = 0x20010500, LENGTH = 0x200
}
_stack_size = 0x2000;
_fault_stack_top = ORIGIN(FAULT_STACK) + LENGTH(FAULT_STACK);

SECTIONS
{
    .vectors : { KEEP(*(.vectors)) } > FLASH
    .marker (ORIGIN(FLASH) + 0x200) : { KEEP(*(.marker)) } > FLASH
    .guard : { *(.guard*) } > FLASH
    .text : { *(.text*) *(.rodata*) . = ALIGN(8); } > FLASH
    .init_array : { KEEP(*(.preinit_array*)) KEEP(*(.init_array*)) } > FLASH
    .ARM.exidx : { *(.ARM.exidx* .ARM.extab*) } > FLASH
    /* The stack is lowest, so an overflow leaves RAM instead of corrupting data. The tick
       also checks the word at _stack_limit. */
    .stack (NOLOAD) : { _stack_limit = .; . += _stack_size; _stack_top = .; } > RAM
    .data : ALIGN(8) { _data_start = .; *(.data*) . = ALIGN(8); _data_end = .; } > RAM AT > FLASH
    _data_load = LOADADDR(.data);
    .bss (NOLOAD) : ALIGN(8) { _bss_start = .; *(.bss*) *(COMMON) . = ALIGN(8); _bss_end = .; } > RAM
    .retained (NOLOAD) : { KEEP(*(.retained)) } > RETAINED
    _image_end = LOADADDR(.data) + SIZEOF(.data);
    /DISCARD/ : { *(.comment) *(.ARM.attributes) *(.note*) }
}
ASSERT(SIZEOF(.vectors) == 0x200, "vector table must fill 0x200 bytes")
ASSERT(SIZEOF(.marker) == 4, "marker missing")
ASSERT(SIZEOF(.init_array) == 0, "static constructors are not run")
