ENTRY(_bifrost_vectors)

SECTIONS
{
    . = 0x02400000;

    .text : {
        KEEP(*(.text.entry))
        . = 0x40;
        KEEP(*(.rodata.config))
        . = 0x80;
        *(.text .text.*)
        *(.rodata .rodata.*)
    }

    /DISCARD/ : {
        *(.ARM.exidx*)
        *(.ARM.extab*)
        *(.comment)
        *(.note*)
    }
}
