/*
 * Linker script for Retro Station OS loadable cores (Xtensa, static PIE).
 *
 * Code/literals start at vaddr 0 in an executable PT_LOAD segment. All
 * read/write data, rodata handles and the GOT live in a second PT_LOAD
 * segment starting on a 64 KiB boundary. The loader maps only the first
 * segment executable and points data symbols at the writable PSRAM alias.
 */
ENTRY(retro_core_entry)

PHDRS
{
    text PT_LOAD FLAGS(5); /* PF_R | PF_X */
    data PT_LOAD FLAGS(6); /* PF_R | PF_W */
    dynamic PT_DYNAMIC FLAGS(6);
}

SECTIONS
{
    . = 0;
    .text : ALIGN(4)
    {
        /* Keep each input file's literal pool directly before its code so
         * l32r (backward-only 256 KiB range) can always reach it. */
        *(.literal .literal.* .lit .lit.* .text .text.*)
    } :text

    . = ALIGN(65536);
    .data : ALIGN(4)
    {
        *(.rodata .rodata.*)
        *(.data .data.*)
        *(.sdata .sdata.*)
        *(.sdata2 .sdata2.*)
        *(.got .got.*)
        *(.got.plt .got.plt.*)
    } :data

    .dynamic : ALIGN(4)
    {
        *(.dynamic .dynamic.*)
    } :data :dynamic

    .bss : ALIGN(4)
    {
        *(.bss .bss.*)
        *(.sbss .sbss.*)
        *(COMMON)
    } :data

    /DISCARD/ :
    {
        *(.comment)
        *(.note .note.*)
        *(.xtensa.info)
        *(.xt.prop)
        *(.eh_frame .eh_frame_hdr)
    }
}
