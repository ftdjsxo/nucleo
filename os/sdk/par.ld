/*
 * Nucleo SDK - come si linka un'app .par
 *
 * Il codice (con i letterali in mezzo, -mtext-section-literals) a 0x10000000, dati e statiche a
 * 0x20000000: mkpar.py tiene le rilocazioni (-q) e il loader (par.c) sposta tutto dove sta davvero
 * (codice nella IRAM, dati nella zona del processo). Le entitlement in testa ai dati.
 */
ENTRY(NUIMain)
SECTIONS
{
    . = 0x10000000;
    .text : { *(.literal .literal.* .text .text.*) }
    . = 0x20000000;
    .rodata : { KEEP(*(.nk_manifest)) *(.rodata .rodata.* .srodata .srodata.*) }
    .data : { *(.data .data.* .sdata .sdata.*) }
    .bss : { *(.bss .bss.* .sbss .sbss.* COMMON) }
    /DISCARD/ : { *(.comment .xtensa.info .xt.* .eh_frame .eh_frame_hdr .note.* .init_array .fini_array .ctors .dtors) }
}
