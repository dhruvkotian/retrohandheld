/*
 * Peanut-GB adapter for Retro Station OS core ABI v1.
 *
 * Peanut-GB is a DMG (original Game Boy) emulator.  It does not implement the
 * Game Boy Color CPU speed / colour palette extensions, so .gbc cartridges
 * run here in DMG compatibility mode (many are playable; CGB-only titles are
 * not).  Audio (ENABLE_SOUND) is intentionally left disabled in this build
 * because the core ABI v1 host has no audio callback for the APU's channels.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "retro_core_abi.h"

#define PEANUT_GB_12_COLOUR 1
#define ENABLE_SOUND 0
#define PEANUT_GB_HIGH_LCD_ACCURACY 0
#include "peanut_gb.h"

#define GB_FB_W 160
#define GB_FB_H 144
#define GB_SAVE_MAX 0x20000u

static struct gb_s g_gb;
static const retro_host_api_t *g_host;
static uint16_t g_fb[GB_FB_W * GB_FB_H];
static uint8_t g_save[GB_SAVE_MAX];
static size_t g_save_len;
static bool g_save_dirty;
static uint32_t g_frames;
static bool g_inited;

/* Classic DMG green palette: shade 0 (lightest) .. 3 (darkest). */
static const uint16_t k_dmg_palette[4] = {
    0x9DE1u, /* #9bbc0f -> RGB565 */
    0x8D61u, /* #8bac0f */
    0x3306u, /* #306230 */
    0x09C1u, /* #0f380f */
};

static uint8_t rom_read(struct gb_s *gb, const uint_fast32_t addr)
{
    (void)gb;
    if (addr >= g_host->rom_size) {
        return 0xFF;
    }
    return g_host->rom_data[addr];
}

static uint8_t cart_read(struct gb_s *gb, const uint_fast32_t addr)
{
    (void)gb;
    if (addr >= g_save_len) {
        return 0xFF;
    }
    return g_save[addr];
}

static void cart_write(struct gb_s *gb, const uint_fast32_t addr,
                       const uint8_t val)
{
    (void)gb;
    if (addr >= g_save_len) {
        return;
    }
    if (g_save[addr] != val) {
        g_save[addr] = val;
        g_save_dirty = true;
    }
}

static void gb_error_cb(struct gb_s *gb, const enum gb_error_e err,
                        const uint16_t addr)
{
    (void)gb;
    char msg[72];
    static const char hex[] = "0123456789abcdef";
    const char *prefix = "Peanut-GB error ";
    size_t o = 0;
    while (prefix[o] != '\0') {
        msg[o] = prefix[o];
        o++;
    }
    msg[o++] = (char)('0' + (err % 10));
    msg[o++] = ' ';
    msg[o++] = '@';
    msg[o++] = '0';
    msg[o++] = 'x';
    msg[o++] = hex[(addr >> 12) & 0xF];
    msg[o++] = hex[(addr >> 8) & 0xF];
    msg[o++] = hex[(addr >> 4) & 0xF];
    msg[o++] = hex[addr & 0xF];
    msg[o] = '\0';
    if (g_host != NULL && g_host->log != NULL) {
        g_host->log(g_host->ctx, RETRO_LOG_WARN, msg);
    }
}

static void lcd_draw_line(struct gb_s *gb, const uint8_t *pixels,
                          const uint_fast8_t line)
{
    (void)gb;
    if (line >= GB_FB_H) {
        return;
    }
    uint16_t *dst = &g_fb[(size_t)line * GB_FB_W];
    for (int x = 0; x < GB_FB_W; x++) {
        uint8_t p = pixels[x];
        uint8_t shade = p & 0x03u;
        dst[x] = k_dmg_palette[shade & 3u];
    }
}

static void flush_save(void)
{
    if (!g_save_dirty || g_save_len == 0 || g_host == NULL ||
        g_host->save_write == NULL) {
        return;
    }
    if (g_host->save_write(g_host->ctx, "cart.sav", g_save, g_save_len)) {
        g_save_dirty = false;
    }
}

static void update_input(void)
{
    uint32_t m = g_host->input_read != NULL
                     ? g_host->input_read(g_host->ctx)
                     : 0;
    uint8_t j = 0xFF;
    if (m & RETRO_INPUT_A)      j &= (uint8_t)~JOYPAD_A;
    if (m & RETRO_INPUT_B)      j &= (uint8_t)~JOYPAD_B;
    if (m & RETRO_INPUT_SELECT) j &= (uint8_t)~JOYPAD_SELECT;
    if (m & RETRO_INPUT_START)  j &= (uint8_t)~JOYPAD_START;
    if (m & RETRO_INPUT_LEFT)   j &= (uint8_t)~JOYPAD_LEFT;
    if (m & RETRO_INPUT_RIGHT)  j &= (uint8_t)~JOYPAD_RIGHT;
    if (m & RETRO_INPUT_UP)     j &= (uint8_t)~JOYPAD_UP;
    if (m & RETRO_INPUT_DOWN)   j &= (uint8_t)~JOYPAD_DOWN;
    g_gb.direct.joypad = j;
}

static bool core_init(const retro_host_api_t *host)
{
    if (host == NULL || host->rom_data == NULL || host->rom_size < 0x150u) {
        return false;
    }
    g_host = host;
    g_save_len = 0;
    g_save_dirty = false;
    g_frames = 0;
    g_inited = false;

    enum gb_init_error_e rc = gb_init(&g_gb, rom_read, cart_read,
                                      cart_write, gb_error_cb, NULL);
    if (rc != GB_INIT_NO_ERROR) {
        const char *msg = "Peanut-GB init failed";
        if (rc == GB_INIT_INVALID_CHECKSUM) {
            msg = "Peanut-GB: invalid cartridge checksum";
        } else if (rc == GB_INIT_CARTRIDGE_UNSUPPORTED) {
            msg = "Peanut-GB: unsupported cartridge type";
        }
        if (host->log != NULL) {
            host->log(host->ctx, RETRO_LOG_ERROR, msg);
        }
        return false;
    }
    gb_init_lcd(&g_gb, lcd_draw_line);

    /* DMG palette: BGP initial value is set by gb_reset, sprites use the
     * standard 0xE4 mapping so they stay visible. */
    g_gb.display.bg_palette[0] = 0;
    g_gb.display.bg_palette[1] = 1;
    g_gb.display.bg_palette[2] = 2;
    g_gb.display.bg_palette[3] = 3;
    g_gb.display.sp_palette[0] = 0;
    g_gb.display.sp_palette[1] = 1;
    g_gb.display.sp_palette[2] = 2;
    g_gb.display.sp_palette[3] = 3;
    g_gb.display.sp_palette[4] = 0;
    g_gb.display.sp_palette[5] = 1;
    g_gb.display.sp_palette[6] = 2;
    g_gb.display.sp_palette[7] = 3;

    size_t save_size = 0;
    if (gb_get_save_size_s(&g_gb, &save_size) == 0 &&
        save_size > 0 && save_size <= GB_SAVE_MAX) {
        g_save_len = save_size;
        for (size_t i = 0; i < g_save_len; i++) {
            g_save[i] = 0;
        }
        if (host->save_read != NULL) {
            int got = host->save_read(host->ctx, "cart.sav", g_save,
                                      g_save_len);
            if (got > 0 && (size_t)got <= g_save_len) {
                /* Loaded existing battery save. */
            }
        }
    }

    g_inited = true;
    if (host->log != NULL) {
        host->log(host->ctx, RETRO_LOG_INFO, "Peanut-GB ready (DMG)");
    }
    return true;
}

static void core_deinit(void)
{
    flush_save();
    g_inited = false;
    g_host = NULL;
}

static void core_run_frame(void)
{
    if (!g_inited || g_host == NULL) {
        return;
    }
    update_input();
    gb_run_frame(&g_gb);
    if (g_host->video_present != NULL) {
        g_host->video_present(g_host->ctx, g_fb, GB_FB_W, GB_FB_H, GB_FB_W);
    }
    g_frames++;
    if ((g_frames % 300u) == 0) {
        flush_save();
    }
}

static const retro_core_api_t g_api = {
    .abi_version = RETRO_CORE_ABI_VERSION,
    .struct_size = sizeof(retro_core_api_t),
    .id = "peanut-gb",
    .name = "Peanut-GB",
    .version = "1.0.0",
    .fps_milli = 59728,
    .init = core_init,
    .deinit = core_deinit,
    .run_frame = core_run_frame,
};

__attribute__((section(".text.retro_core_entry")))
const retro_core_api_t *retro_core_entry(void)
{
    return &g_api;
}
