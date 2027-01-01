/*
 * Nofrendo adapter for Retro Station OS core ABI v1.
 * Nofrendo is distributed under the GNU GPL v2 (see COPYING).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "retro_core_abi.h"
#include "nes/nes.h"
#include "palettes.h"

extern void (*core_stub_log)(int level, const char *msg);

#define NES_FB_W 256
#define NES_FB_H 240
#define NES_SAVE_NAME "cart.sav"

static const retro_host_api_t *g_host;
static nes_t *g_nes;
static bool g_inited;
static uint32_t g_frames;
static uint8_t g_vidbuf[NES_SCREEN_PITCH * NES_SCREEN_HEIGHT];
static uint16_t g_rgb[NES_FB_W * NES_FB_H];
static uint16_t g_pal[256];
static uint8_t g_save_copy[64 * 1024];
static size_t g_save_len;
static bool g_save_dirty;

static void host_log_bridge(int level, const char *msg)
{
    if (g_host != NULL && g_host->log != NULL && msg != NULL) {
        int lv = RETRO_LOG_INFO;
        if (level <= 1) lv = RETRO_LOG_ERROR;
        else if (level == 2) lv = RETRO_LOG_WARN;
        else if (level >= 4) lv = RETRO_LOG_DEBUG;
        g_host->log(g_host->ctx, lv, msg);
    }
}

static void build_palette(void)
{
    const uint8_t *p = nes_palettes[0];
    for (int i = 0; i < 64; i++) {
        uint16_t c = (uint16_t)(((p[i * 3] >> 3) << 11) |
                                ((p[i * 3 + 1] >> 2) << 5) |
                                (p[i * 3 + 2] >> 3));
        g_pal[i] = c;
        g_pal[i + 64] = c;
        g_pal[i + 128] = c;
    }
    for (int i = 0; i < 8; i++) {
        const uint8_t *rgb = &gui_pal[i * 3];
        g_pal[192 + i] = (uint16_t)(((rgb[0] >> 3) << 11) |
                                    ((rgb[1] >> 2) << 5) |
                                    (rgb[2] >> 3));
    }
}

static void map_input(void)
{
    uint32_t m = g_host->input_read != NULL
                     ? g_host->input_read(g_host->ctx)
                     : 0;
    int state = 0;
    if (m & RETRO_INPUT_A)      state |= NES_PAD_A;
    if (m & RETRO_INPUT_B)      state |= NES_PAD_B;
    if (m & RETRO_INPUT_SELECT) state |= NES_PAD_SELECT;
    if (m & RETRO_INPUT_START)  state |= NES_PAD_START;
    if (m & RETRO_INPUT_UP)     state |= NES_PAD_UP;
    if (m & RETRO_INPUT_DOWN)   state |= NES_PAD_DOWN;
    if (m & RETRO_INPUT_LEFT)   state |= NES_PAD_LEFT;
    if (m & RETRO_INPUT_RIGHT)  state |= NES_PAD_RIGHT;
    input_update(0, state);
}

static void load_save(void)
{
    if (g_nes == NULL || g_nes->cart == NULL || g_nes->cart->prg_ram == NULL) {
        return;
    }
    size_t len = (size_t)g_nes->cart->prg_ram_banks * ROM_PRG_BANK_SIZE;
    if (len == 0 || len > sizeof(g_save_copy)) {
        return;
    }
    memset(g_save_copy, 0, sizeof(g_save_copy));
    g_save_len = len;
    if (g_host->save_read != NULL) {
        int got = g_host->save_read(g_host->ctx, NES_SAVE_NAME,
                                    g_save_copy, g_save_len);
        if (got > 0) {
            size_t n = (size_t)got < g_save_len ? (size_t)got : g_save_len;
            memcpy(g_nes->cart->prg_ram, g_save_copy, n);
        }
    }
}

static void poll_save(void)
{
    if (g_nes == NULL || g_nes->cart == NULL || g_nes->cart->prg_ram == NULL ||
        g_save_len == 0) {
        return;
    }
    if (memcmp(g_save_copy, g_nes->cart->prg_ram, g_save_len) != 0) {
        memcpy(g_save_copy, g_nes->cart->prg_ram, g_save_len);
        g_save_dirty = true;
    }
    if (g_save_dirty && g_host->save_write != NULL) {
        if (g_host->save_write(g_host->ctx, NES_SAVE_NAME,
                               g_save_copy, g_save_len)) {
            g_save_dirty = false;
        }
    }
}

static bool core_init(const retro_host_api_t *host)
{
    if (host == NULL || host->rom_data == NULL || host->rom_size < 16) {
        return false;
    }
    g_host = host;
    g_inited = false;
    g_frames = 0;
    g_save_len = 0;
    g_save_dirty = false;
    core_stub_log = host_log_bridge;

    build_palette();
    memset(g_vidbuf, 0, sizeof(g_vidbuf));
    memset(g_rgb, 0, sizeof(g_rgb));

    g_nes = nes_init(SYS_DETECT, RETRO_AUDIO_SAMPLE_RATE, true, NULL);
    if (g_nes == NULL) {
        if (host->log != NULL) {
            host->log(host->ctx, RETRO_LOG_ERROR, "Nofrendo init failed");
        }
        return false;
    }

    rom_t *cart = rom_loadmem((uint8 *)host->rom_data, host->rom_size);
    if (cart == NULL) {
        if (host->log != NULL) {
            host->log(host->ctx, RETRO_LOG_ERROR,
                      "Nofrendo: invalid NES ROM");
        }
        nes_shutdown();
        g_host = NULL;
        core_stub_log = NULL;
        return false;
    }
    if (nes_insertcart(cart) != 0) {
        if (host->log != NULL) {
            host->log(host->ctx, RETRO_LOG_ERROR,
                      "Nofrendo: unsupported mapper");
        }
        g_nes = NULL;
        g_host = NULL;
        core_stub_log = NULL;
        return false;
    }

    nes_setvidbuf(g_vidbuf);
    load_save();
    g_inited = true;
    if (host->log != NULL) {
        host->log(host->ctx, RETRO_LOG_INFO, "Nofrendo ready");
    }
    return true;
}

static void core_deinit(void)
{
    if (g_inited) {
        poll_save();
        nes_shutdown();
    }
    g_inited = false;
    g_nes = NULL;
    core_stub_log = NULL;
    g_host = NULL;
}

static void core_run_frame(void)
{
    if (!g_inited || g_nes == NULL) {
        return;
    }
    map_input();
    nes_emulate(true);

    const uint8_t *src = g_vidbuf;
    for (int y = 0; y < NES_FB_H; y++) {
        const uint8_t *s = src + y * NES_SCREEN_PITCH + NES_SCREEN_OVERDRAW;
        uint16_t *d = g_rgb + y * NES_FB_W;
        for (int x = 0; x < NES_FB_W; x++) {
            uint8_t p = s[x];
            d[x] = p >= 192 ? g_pal[p] : g_pal[p & 0x3F];
        }
    }
    if (g_host->video_present != NULL) {
        g_host->video_present(g_host->ctx, g_rgb, NES_FB_W, NES_FB_H, NES_FB_W);
    }

    if (g_nes->apu != NULL && g_nes->apu->buffer != NULL &&
        g_host->audio_submit != NULL) {
        g_host->audio_submit(g_host->ctx, (const int16_t *)g_nes->apu->buffer,
                             (size_t)g_nes->apu->samples_per_frame);
    }

    g_frames++;
    if ((g_frames % 180u) == 0) {
        poll_save();
    }
}

static const retro_core_api_t g_api = {
    .abi_version = RETRO_CORE_ABI_VERSION,
    .struct_size = sizeof(retro_core_api_t),
    .id = "nofrendo",
    .name = "Nofrendo NES",
    .version = "1.0.0",
    .fps_milli = 60000,
    .init = core_init,
    .deinit = core_deinit,
    .run_frame = core_run_frame,
};

const retro_core_api_t *retro_core_entry(void)
{
    return &g_api;
}
