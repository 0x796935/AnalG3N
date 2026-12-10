/*
 * Sparrow2 CP Cortex-M7 volatile hook linker script (G3 01.00.1400/1600).
 * - Code + 4 KiB ITCM-resident g_lut64 live in verified writable zero-wait-state CP ITCM
 *   at 0x0006e500..0x0006ffff (6,912 B free past cp.bin end @ 0x6e490 -> 0 L1D misses!).
 * - Writable .bss (g_st, ~64 B) lives at 0x611fe000..0x611fefff (4 KiB, cached WT via CP MPU R12; ZERO SHARERAM writes!).
 * - Lock-free AP <-> CP control block lives at 0x611ff000..0x611fffff (4 KiB Non-Cacheable via CP MPU R13).
 */
ENTRY(cp_hook_idle)

MEMORY
{
    CP_ITCM (rx) : ORIGIN = 0x0006e500, LENGTH = 0x1b00
    CP_RAM  (rw) : ORIGIN = 0x611fe000, LENGTH = 4K
}

SECTIONS
{
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        *(.rodata .rodata.*)
    } > CP_ITCM

    .bss (NOLOAD) : {
        __cp_bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __cp_bss_end = .;
    } > CP_RAM

    /DISCARD/ : {
        *(.ARM.exidx*)
        *(.ARM.extab*)
        *(.comment)
        *(.note*)
    }
}
