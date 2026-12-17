SECTIONS { . = 0x48F00000; .text : { *(.text.entry) *(.text*) *(.rodata*) . = ALIGN(4); k1_hdr = .; } /DISCARD/ : { *(.data*) *(.bss*) *(.ARM.*) *(.comment) } }
