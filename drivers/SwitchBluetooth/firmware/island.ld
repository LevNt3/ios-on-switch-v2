ENTRY(switch_bt_early_init)

MEMORY
{
    ISLAND (rwx) : ORIGIN = 0x0020d5e8, LENGTH = 0x1800
}

SECTIONS
{
    . = ORIGIN(ISLAND);
    switch_bt_island_start = .;

    .config : ALIGN(4) {
        KEEP(*(.switch_bt_config))
    } > ISLAND

    .text : ALIGN(4) {
        *(.text.switch_bt_early_init)
        *(.text*)
    } > ISLAND

    .rodata : ALIGN(4) {
        *(.rodata*)
    } > ISLAND

    .data : ALIGN(4) {
        *(.data*)
    } > ISLAND

    . = ALIGN(4);
    switch_bt_bss_start = .;

    .bss (NOLOAD) : ALIGN(4) {
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
    } > ISLAND

    switch_bt_island_end = .;

    /DISCARD/ : {
        *(.ARM.exidx*)
        *(.ARM.extab*)
        *(.comment*)
        *(.note*)
    }
}
