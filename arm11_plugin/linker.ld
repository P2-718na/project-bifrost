OUTPUT_FORMAT("elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(_plugin_start)

SECTIONS
{
    /* Embedded inside TwlBg.cxi .text DsFatalError vtable cave (position-independent) */
    . = 0x00302728;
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
