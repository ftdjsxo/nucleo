/*
 * Nucleo - kernel dei pixel in assembler con le istruzioni vettoriali PIE dell'ESP32-S3
 *
 * I registri q0..q7 sono da 128 bit: 8 pixel RGB565 alla volta. I buffer sono
 * nell'ordine di byte del pannello (big endian): per la miscela si separano i
 * byte alti (RRRRRGGG) da quelli bassi (GGGBBBBB) di 16 pixel con ee.vunzip.8,
 * si lavora su 16 corsie da 8 bit e si rimettono insieme con ee.vzip.8.
 * Gli shift a 32 bit (ee.vsr.32 / ee.vsl.32, quantita' in SAR) sconfinano nel
 * byte vicino: le maschere puliscono ogni corsia.
 *
 * Indirizzi allineati a 16 byte; testa e coda delle righe le fa il C (gfx.c).
 */

    .section .iram1.pie, "ax", @progbits
    .align  4

/*
 * void pie_fill_blocks(uint16_t *dst, uint32_t blocks8, uint32_t pattern)
 *   a2 = destinazione (16 byte), a3 = blocchi da 8 pixel, a4 = due pixel ripetuti
 */
    .global pie_fill_blocks
    .type   pie_fill_blocks, @function
pie_fill_blocks:
    entry       a1, 32
    ee.movi.32.q    q0, a4, 0
    ee.movi.32.q    q0, a4, 1
    ee.movi.32.q    q0, a4, 2
    ee.movi.32.q    q0, a4, 3
    loopnez     a3, .Lfill_end
    ee.vst.128.ip   q0, a2, 16
.Lfill_end:
    retw.n
    .size   pie_fill_blocks, . - pie_fill_blocks

/*
 * void pie_blend_blocks(uint16_t *dst, uint32_t blocks16, const uint8_t k[6])
 *   a2 = pixel (16 byte), a3 = blocchi da 16 pixel,
 *   a4 = { fgR, fgG, fgB, alpha 0..32, 0x1F, 0x07 }
 *   ogni canale: bg + ((fg - bg) * alpha >> 5)
 *
 *   q5 = 0x07 per corsia, q6 = 0x1F per corsia, q7 = alpha per corsia
 */
    .align  4
    .global pie_blend_blocks
    .type   pie_blend_blocks, @function
pie_blend_blocks:
    entry       a1, 32
    addi        a5, a4, 1           /* fgG */
    addi        a6, a4, 2           /* fgB */
    addi        a7, a4, 3
    ee.vldbc.8  q7, a7              /* alpha */
    addi        a7, a4, 4
    ee.vldbc.8  q6, a7              /* 0x1F */
    addi        a7, a4, 5
    ee.vldbc.8  q5, a7              /* 0x07 */
    loopnez     a3, .Lblend_end

    ee.vld.128.ip   q0, a2, 16      /* pixel 0..7 */
    ee.vld.128.ip   q1, a2, -16     /* pixel 8..15, puntatore di nuovo all'inizio */
    ee.vunzip.8     q0, q1          /* q0 = byte alti, q1 = byte bassi */

    /* rosso: (H >> 3) & 0x1F */
    ssai        3
    ee.vsr.32   q2, q0
    ee.andq     q2, q2, q6
    ee.vldbc.8  q3, a4
    ee.vsubs.s8 q3, q3, q2
    ssai        5
    ee.vmul.s8  q3, q3, q7
    ee.vadds.s8 q2, q2, q3          /* q2 = R' */

    /* verde: ((H & 7) << 3) | ((L >> 5) & 7) */
    ee.andq     q3, q0, q5
    ssai        3
    ee.vsl.32   q3, q3
    ssai        5
    ee.vsr.32   q0, q1
    ee.andq     q0, q0, q5
    ee.orq      q3, q3, q0
    ee.vldbc.8  q0, a5
    ee.vsubs.s8 q0, q0, q3
    ee.vmul.s8  q0, q0, q7
    ee.vadds.s8 q3, q3, q0          /* q3 = G' */

    /* blu: L & 0x1F */
    ee.andq     q4, q1, q6
    ee.vldbc.8  q0, a6
    ee.vsubs.s8 q0, q0, q4
    ee.vmul.s8  q0, q0, q7
    ee.vadds.s8 q4, q4, q0          /* q4 = B' */

    /* byte alti: (R' << 3) | ((G' >> 3) & 7) */
    ssai        3
    ee.vsl.32   q2, q2
    ee.vsr.32   q0, q3
    ee.andq     q0, q0, q5
    ee.orq      q2, q2, q0
    /* byte bassi: ((G' & 7) << 5) | B' */
    ee.andq     q3, q3, q5
    ssai        5
    ee.vsl.32   q3, q3
    ee.orq      q3, q3, q4

    ee.vzip.8   q2, q3              /* di nuovo pixel nell'ordine del pannello */
    ee.vst.128.ip   q2, a2, 16
    ee.vst.128.ip   q3, a2, 16
.Lblend_end:
    retw.n
    .size   pie_blend_blocks, . - pie_blend_blocks

/*
 * void pie_shade_blocks(uint16_t *dst, uint32_t blocks16, const uint8_t *alpha, const uint8_t k[2])
 *   a2 = pixel (allineati a 8 byte: le righe di una striscia larga 172 px lo sono tutte),
 *   a3 = blocchi da 16 pixel, a4 = alfa di ogni pixel 0..32 (16 byte per blocco, allineati a 16),
 *   a5 = { 0x1F, 0x07 }
 *   scurisce verso il nero, pixel per pixel: c - (c * alfa >> 5) su ogni canale
 *   (lo stesso conto di pie_blend_blocks con il colore nero, ma con l'alfa in una corsia per pixel)
 */
    .align  4
    .global pie_shade_blocks
    .type   pie_shade_blocks, @function
pie_shade_blocks:
    entry       a1, 32
    ee.vldbc.8  q6, a5              /* 0x1F */
    addi        a6, a5, 1
    ee.vldbc.8  q5, a6              /* 0x07 */
    loopnez     a3, .Lshade_end

    ee.vld.128.ip   q7, a4, 16      /* alfa dei 16 pixel */
    ee.vld.l.64.ip  q0, a2, 8       /* a meta': le righe sono allineate a 8, non a 16 */
    ee.vld.h.64.ip  q0, a2, 8
    ee.vld.l.64.ip  q1, a2, 8
    ee.vld.h.64.ip  q1, a2, -24     /* di nuovo all'inizio del blocco */
    ee.vunzip.8     q0, q1          /* q0 = byte alti, q1 = byte bassi */

    /* rosso: R - (R * a >> 5) */
    ssai        3
    ee.vsr.32   q2, q0
    ee.andq     q2, q2, q6
    ee.zero.q   q3
    ee.vsubs.s8 q3, q3, q2
    ssai        5
    ee.vmul.s8  q3, q3, q7
    ee.vadds.s8 q2, q2, q3          /* q2 = R' */

    /* verde */
    ee.andq     q3, q0, q5
    ssai        3
    ee.vsl.32   q3, q3
    ssai        5
    ee.vsr.32   q0, q1
    ee.andq     q0, q0, q5
    ee.orq      q3, q3, q0
    ee.zero.q   q0
    ee.vsubs.s8 q0, q0, q3
    ee.vmul.s8  q0, q0, q7
    ee.vadds.s8 q3, q3, q0          /* q3 = G' */

    /* blu */
    ee.andq     q4, q1, q6
    ee.zero.q   q0
    ee.vsubs.s8 q0, q0, q4
    ee.vmul.s8  q0, q0, q7
    ee.vadds.s8 q4, q4, q0          /* q4 = B' */

    /* byte alti: (R' << 3) | ((G' >> 3) & 7) */
    ssai        3
    ee.vsl.32   q2, q2
    ee.vsr.32   q0, q3
    ee.andq     q0, q0, q5
    ee.orq      q2, q2, q0
    /* byte bassi: ((G' & 7) << 5) | B' */
    ee.andq     q3, q3, q5
    ssai        5
    ee.vsl.32   q3, q3
    ee.orq      q3, q3, q4

    ee.vzip.8   q2, q3
    ee.vst.l.64.ip  q2, a2, 8
    ee.vst.h.64.ip  q2, a2, 8
    ee.vst.l.64.ip  q3, a2, 8
    ee.vst.h.64.ip  q3, a2, 8
.Lshade_end:
    retw.n
    .size   pie_shade_blocks, . - pie_shade_blocks
