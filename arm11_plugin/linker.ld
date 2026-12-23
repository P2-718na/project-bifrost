OUTPUT_FORMAT("elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(_plugin_start)

SECTIONS
{
    . = 0x0012F000;
    .text : {
        KEEP(*(.text.entry))
        *(.text*)
        *(.rodata*)
        *(.data*)
        . = ALIGN(4);
        _plugin_end = .;
    }
    /DISCARD/ : {
        *(.ARM.attributes)
        *(.comment)
        *(.note*)
    }
}
