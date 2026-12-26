ENTRY(switch_bt_test_reset)

MEMORY
{
    VECTORS (rx) : ORIGIN = 0x00000000, LENGTH = 0x00000100
    ISLAND (rwx) : ORIGIN = 0x0020d5e8, LENGTH = 0x00001800
    TESTRAM (rwx) : ORIGIN = 0x20000000, LENGTH = 0x00100000
}

SECTIONS
{
    .vectors : ALIGN(4) {
        KEEP(*(.vectors))
    } > VECTORS

    .island_code 0x0020d5e8 : ALIGN(4) {
        switch_bt_island_start = .;
        *(.text.switch_bt_early_init)
        *main.o(.text* .rodata* .data*)
        *guards.o(.text* .rodata* .data*)
        *filter.o(.text* .rodata* .data*)
        *coalesce.o(.text* .rodata* .data*)
        . = ALIGN(4);
        switch_bt_bss_start = .;
        *main.o(.bss* COMMON)
        *guards.o(.bss* COMMON)
        *filter.o(.bss* COMMON)
        *coalesce.o(.bss* COMMON)
        . = ALIGN(4);
        switch_bt_island_end = .;
    } > ISLAND

    .text : ALIGN(4) {
        *(.text*)
    } > TESTRAM

    .rodata : ALIGN(4) {
        *(.rodata*)
    } > TESTRAM

    .data : ALIGN(4) {
        *(.data*)
    } > TESTRAM

    .bss (NOLOAD) : ALIGN(4) {
        switch_bt_test_bss_start = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        switch_bt_test_bss_end = .;
    } > TESTRAM

    switch_bt_test_stack_top = ORIGIN(TESTRAM) + LENGTH(TESTRAM);

    /DISCARD/ : {
        *(.ARM.exidx*)
        *(.ARM.extab*)
        *(.comment*)
        *(.note*)
    }
}
