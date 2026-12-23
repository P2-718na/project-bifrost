OUTPUT_FORMAT("elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(_plugin_start)

SECTIONS
{
    /* Embedded inside TwlBg's live 0x00100000 inner code segment (zero inner callers) */
    . = 0x00100620;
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
