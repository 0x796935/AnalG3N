MEMORY {
    ITCM (rwx) : ORIGIN = 0x00010000, LENGTH = 0x00010000
}

SECTIONS {
    .text 0x00010000 : {
        KEEP(*(.vectors))
        *(.text*)
        *(.rodata*)
    } > ITCM

    .data : {
        *(.data*)
    } > ITCM

    .bss (NOLOAD) : {
        *(.bss*)
        *(COMMON)
    } > ITCM
}
