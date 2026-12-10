/*
 * Sparrow2 AP ITCM volatile hook linker script (N3 fw 01.00.0900).
 * - Code + rodata live in unused AP ITCM (0x00051000..0x00056fff), mapped RX (AP=6, XN=0) by MPU R0.
 * - Writable .bss lives in unused former LK SRAM (0x61180000..0x6118ffff), already mapped
 *   full RW (AP=3, XN=1) by stock AP MPU R4 (0x61000000..0x61200000).
 */
ENTRY(odji_omc_hook)

MEMORY
{
    HOOK_ITCM (rx) : ORIGIN = 0x00051000, LENGTH = 24K
    HOOK_RAM  (rw) : ORIGIN = 0x61180000, LENGTH = 512K
}

SECTIONS
{
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        *(.rodata .rodata.*)
    } > HOOK_ITCM

    .bss (NOLOAD) : {
        __bss_start = .;
        KEEP(*(.bss.odji_diag))   /* g_diag at 0x61180000: the daemon's "stalllog" reads it there */
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    } > HOOK_RAM

    /DISCARD/ : {
        *(.ARM.exidx*)
        *(.ARM.extab*)
        *(.comment)
        *(.note*)
    }
}
