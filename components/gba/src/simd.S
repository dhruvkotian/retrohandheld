/* ESP32-S3 PIE (128-bit SIMD) helpers for the GBA renderer.
 *
 * void espgba_convert_line_simd(uint16_t *dst, const uint16_t *src,
 *                               const uint32_t *masks)
 *
 * Converts a scanline of 240 GBA 15-bit BGR555 colors into the byte-swapped
 * RGB565 format expected by the panel (PIX_BE_565).  The C macro is:
 *   ((c & 0x001f) << 3)  | ((c & 0x0380) >> 7) | ((c & 0x0060) << 9) |
 *   ((c & 0x0200) << 4)  | ((c & 0x7c00) >> 2)
 * Each 32-bit lane holds two independent 16-bit colors: every mask and shift
 * works within its own 16-bit half (no cross-half carry), so eight pixels are
 * converted per 128-bit vector iteration.
 *
 * masks[] must be 16-byte aligned and contain, in order:
 *   0x001f001f, 0x03800380, 0x00600060, 0x02000200, 0x7c007c00
 * Both dst and src must be 16-byte aligned.  240 pixels = 30 iterations.
 */

    .text
    .align 4
    .global espgba_convert_line_simd
    .type   espgba_convert_line_simd,@function

espgba_convert_line_simd:
    entry   a1, 32
    /* a2 = dst, a3 = src, a4 = masks */
    /* EE.VLDBC.32 does not advance the address on this core/assembler
     * combination, so step the pointer explicitly. */
    ee.vldbc.32 q4, a4          /* mask 0x001f001f */
    addi    a4, a4, 4
    ee.vldbc.32 q5, a4          /* mask 0x03800380 */
    addi    a4, a4, 4
    ee.vldbc.32 q6, a4          /* mask 0x00600060 */
    addi    a4, a4, 4
    ee.vldbc.32 q7, a4          /* mask 0x02000200 */
    addi    a4, a4, 4
    ee.vldbc.32 q0, a4          /* mask 0x7c007c00 */

    movi    a5, 3
    movi    a6, 7
    movi    a7, 9
    movi    a8, 4
    movi    a9, 2
    movi    a10, 30

    loopnez a10, .Lconv_loop
        ee.vld.128.ip q1, a3, 16

        wsr.sar a5
        ee.andq q2, q1, q4
        ee.vsl.32 q2, q2

        wsr.sar a6
        ee.andq q3, q1, q5
        ee.vsr.32 q3, q3
        ee.orq q2, q2, q3

        wsr.sar a7
        ee.andq q3, q1, q6
        ee.vsl.32 q3, q3
        ee.orq q2, q2, q3

        wsr.sar a8
        ee.andq q3, q1, q7
        ee.vsl.32 q3, q3
        ee.orq q2, q2, q3

        wsr.sar a9
        ee.andq q3, q1, q0
        ee.vsr.32 q3, q3
        ee.orq q2, q2, q3

        ee.vst.128.ip q2, a2, 16
    .Lconv_loop:
    retw.n
    .size espgba_convert_line_simd, . - espgba_convert_line_simd


/* void espgba_copy_line_simd(uint16_t *dst, const uint16_t *src)
 * Copy 240 pixels (480 bytes) from an internal scratch line to the PSRAM
 * scanout line when the renderer already produced panel-order RGB565. */
    .text
    .align 4
    .global espgba_copy_line_simd
    .type   espgba_copy_line_simd,@function

espgba_copy_line_simd:
    entry   a1, 32
    movi    a4, 7
    loopnez a4, .Lcopy_loop
        ee.vld.128.ip q0, a3, 16
        ee.vld.128.ip q1, a3, 16
        ee.vld.128.ip q2, a3, 16
        ee.vld.128.ip q3, a3, 16
        ee.vst.128.ip q0, a2, 16
        ee.vst.128.ip q1, a2, 16
        ee.vst.128.ip q2, a2, 16
        ee.vst.128.ip q3, a2, 16
    .Lcopy_loop:
    ee.vld.128.ip q0, a3, 16
    ee.vld.128.ip q1, a3, 16
    ee.vst.128.ip q0, a2, 16
    ee.vst.128.ip q1, a2, 16
    retw.n
    .size espgba_copy_line_simd, . - espgba_copy_line_simd
