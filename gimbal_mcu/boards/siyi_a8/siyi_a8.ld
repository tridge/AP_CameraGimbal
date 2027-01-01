/* SIYI A8 Mini V3 application behind the factory loader 0.2.1. */
ENTRY(reset_handler)
MEMORY
{
    FLASH (rx)  : ORIGIN = 0x08003800, LENGTH = 488K   /* the loader's window. IMAGE_END below is the real limit */
    RAM (rwx)   : ORIGIN = 0x20000000, LENGTH = 0x10400
    /* Inside the RAM that stock uses (to 0x200107C7) and above the loader's RAM. */
    RETAINED (rw) : ORIGIN = 0x20010400, LENGTH = 0x100
    FAULT_STACK (rw) : ORIGIN = 0x20010500, LENGTH = 0x200
}
_stack_size = 0x4000;  /* Pointing::init alone takes 8.5 KB. path-levels-and-points checks the margin */
_fault_stack_top = ORIGIN(FAULT_STACK) + LENGTH(FAULT_STACK);

SECTIONS
{
    .vectors : { KEEP(*(.vectors)) } > FLASH
    .marker (ORIGIN(FLASH) + 0x200) : { KEEP(*(.marker)) } > FLASH
    .guard : { *(.guard*) } > FLASH
    /* Identity of this exact image, for the boot guard. */
    .identity : { _build_id = . + 16; KEEP(*(.note.gnu.build-id)) } > FLASH
    .fwid : { KEEP(*(.fwid)) } > FLASH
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
    /DISCARD/ : { *(.comment) *(.ARM.attributes) }
}
/* build.mk defines IMAGE_END from tools/a8_loader_protocol.py. Settings and start marks follow it. */
ASSERT(_image_end <= IMAGE_END, "the image reaches its saved settings")
ASSERT(SIZEOF(.vectors) == 0x200, "vector table must fill 0x200 bytes")
ASSERT(SIZEOF(.marker) == 4, "marker missing")
ASSERT(SIZEOF(.init_array) == 0, "static constructors are not run")
ASSERT(SIZEOF(.identity) == 36, "SHA-1 build ID missing")
/* The loader pops 16 bytes upward from the vector's stack pointer before the jump. If that
   leaves RAM it faults on every boot and only SWD recovers the unit. Stock proves RAM up to
   0x200107C7 only. */
ASSERT(_stack_top + 16 <= 0x200107C8 - 0x400, "initial stack pointer too close to the end of RAM")
