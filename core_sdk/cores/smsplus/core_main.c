/*
 * SMS Plus adapter for Retro Station OS core ABI v1.
 * Supports Sega Master System, Game Gear and SG-1000.
 * SMS Plus is distributed under the GNU GPL v2 (see COPYING).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "retro_core_abi.h"
#include "shared.h"

extern void (*core_stub_log)(int level, const char *msg);

#define SMS_FB_W 256
#define SMS_FB_H 240
#define SMS_SAVE_SIZE 0x8000u
#define SMS_SAVE_NAME "cart.sav"
#define SMS_AUDIO_MAX_FRAMES 2048u

static const retro_host_api_t *g_host;
static bool g_inited;
static uint32_t g_frames;
static uint8_t g_fb8[SMS_FB_W * SMS_FB_H];
static uint16_t g_rgb[SMS_FB_W * SMS_FB_H];
static uint16_t g_pal_source[256];
static uint16_t g_pal565[256];
static int16_t g_audio[SMS_AUDIO_MAX_FRAMES * 2];
static uint8_t g_save_copy[SMS_SAVE_SIZE];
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

static bool has_suffix_ci(const char *name, const char *suffix)
{
    if (name == NULL || suffix == NULL) return false;
    size_t n = strlen(name), s = strlen(suffix);
    if (n < s) return false;
    const char *a = name + (n - s);
    for (size_t i = 0; i < s; i++) {
        char x = a[i], y = suffix[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

static void map_input(void)
{
    uint32_t m = g_host->input_read != NULL
                     ? g_host->input_read(g_host->ctx)
                     : 0;
    uint8_t pad = 0;
    uint8_t sys = 0;
    if (m & RETRO_INPUT_UP)    pad |= INPUT_UP;
    if (m & RETRO_INPUT_DOWN)  pad |= INPUT_DOWN;
    if (m & RETRO_INPUT_LEFT)  pad |= INPUT_LEFT;
    if (m & RETRO_INPUT_RIGHT) pad |= INPUT_RIGHT;
    if (m & RETRO_INPUT_A)     pad |= INPUT_BUTTON1;
    if (m & RETRO_INPUT_B)     pad |= INPUT_BUTTON2;
    if (m & RETRO_INPUT_START) sys |= INPUT_START | INPUT_PAUSE;
    if (m & RETRO_INPUT_SELECT) sys |= INPUT_RESET;
    input.pad[0] = pad;
    input.pad[1] = 0;
    input.system = sys;
}

static void load_save(void)
{
    memset(g_save_copy, 0, sizeof(g_save_copy));
    if (g_host->save_read != NULL && cart.sram != NULL) {
        int got = g_host->save_read(g_host->ctx, SMS_SAVE_NAME,
                                    g_save_copy, SMS_SAVE_SIZE);
        if (got > 0) {
            size_t n = (size_t)got < SMS_SAVE_SIZE ? (size_t)got : SMS_SAVE_SIZE;
            memcpy(cart.sram, g_save_copy, n);
        }
    }
}

static void poll_save(void)
{
    if (cart.sram == NULL) return;
    if (memcmp(g_save_copy, cart.sram, SMS_SAVE_SIZE) != 0) {
        memcpy(g_save_copy, cart.sram, SMS_SAVE_SIZE);
        g_save_dirty = true;
    }
    if (g_save_dirty && g_host->save_write != NULL) {
        if (g_host->save_write(g_host->ctx, SMS_SAVE_NAME,
                               g_save_copy, SMS_SAVE_SIZE)) {
            g_save_dirty = false;
        }
    }
}

static bool core_init(const retro_host_api_t *host)
{
    if (host == NULL || host->rom_data == NULL || host->rom_size < 0x4000) {
        return false;
    }
    g_host = host;
    g_inited = false;
    g_frames = 0;
    g_save_dirty = false;
    core_stub_log = host_log_bridge;

    memset(&smsplus, 0, sizeof(smsplus));
    memset(g_fb8, 0, sizeof(g_fb8));
    memset(g_rgb, 0, sizeof(g_rgb));
    memset(g_pal_source, 0, sizeof(g_pal_source));
    memset(g_pal565, 0, sizeof(g_pal565));
    memset(g_save_copy, 0, sizeof(g_save_copy));

    bitmap.data = g_fb8;
    bitmap.width = SMS_FB_W;
    bitmap.height = SMS_FB_H;
    bitmap.pitch = SMS_FB_W;
    bitmap.granularity = 1;

    system_reset_config();
    option.sndrate = RETRO_AUDIO_SAMPLE_RATE;
    option.country = 1;       /* USA / NTSC 60 Hz */
    option.fm = SND_NONE;
    option.overscan = 0;
    option.spritelimit = 1;
    option.extra_gg = 0;
    option.use_bios = 0;

    if (has_suffix_ci(host->rom_name, ".gg")) {
        option.console = 3;
    } else if (has_suffix_ci(host->rom_name, ".sg")) {
        option.console = 5;
    } else {
        option.console = 0;
    }

    if (!load_rom((void *)host->rom_data, (int)host->rom_size,
                  (int)host->rom_size)) {
        if (host->log != NULL) {
            host->log(host->ctx, RETRO_LOG_ERROR,
                      "SMS Plus: unsupported ROM size");
        }
        g_host = NULL;
        core_stub_log = NULL;
        return false;
    }

    load_save();
    system_poweron();
    g_inited = true;
    if (host->log != NULL) {
        host->log(host->ctx, RETRO_LOG_INFO, "SMS Plus ready");
    }
    return true;
}

static void core_deinit(void)
{
    if (g_inited) {
        poll_save();
        system_shutdown();
        if (cart.sram != NULL) {
            free(cart.sram);
            cart.sram = NULL;
        }
    }
    g_inited = false;
    core_stub_log = NULL;
    g_host = NULL;
}

static void core_run_frame(void)
{
    if (!g_inited) return;
    map_input();
    system_frame(0);

    if (render_copy_palette(g_pal_source)) {
        for (int i = 0; i < 256; i++) {
            uint16_t c = g_pal_source[i];
            g_pal565[i] = (uint16_t)((c << 8) | (c >> 8));
        }
    }

    int vx = bitmap.viewport.x;
    int vy = 0;
    int vw = bitmap.viewport.w;
    int vh = bitmap.viewport.h;
    if (vw <= 0 || vh <= 0 || vx + vw > SMS_FB_W || vh > SMS_FB_H) {
        vx = 0; vy = 0; vw = SMS_FB_W; vh = 192;
    }
    for (int y = 0; y < vh; y++) {
        const uint8_t *s = g_fb8 + (vy + y) * SMS_FB_W + vx;
        uint16_t *d = g_rgb + y * vw;
        for (int x = 0; x < vw; x++) {
            d[x] = g_pal565[s[x] & PIXEL_MASK];
        }
    }
    if (g_host->video_present != NULL) {
        g_host->video_present(g_host->ctx, g_rgb, vw, vh, vw);
    }

    if (snd.enabled && snd.stream[0] != NULL && snd.stream[1] != NULL &&
        g_host->audio_submit != NULL) {
        int count = snd.sample_count;
        if (count > (int)SMS_AUDIO_MAX_FRAMES) {
            count = (int)SMS_AUDIO_MAX_FRAMES;
        }
        for (int i = 0; i < count; i++) {
            int l = ((int)snd.stream[0][i] * 11) / 4;
            int r = ((int)snd.stream[1][i] * 11) / 4;
            if (l > 32767) l = 32767;
            if (l < -32768) l = -32768;
            if (r > 32767) r = 32767;
            if (r < -32768) r = -32768;
            g_audio[i * 2] = (int16_t)l;
            g_audio[i * 2 + 1] = (int16_t)r;
        }
        g_host->audio_submit(g_host->ctx, g_audio, (size_t)count);
    }

    g_frames++;
    if ((g_frames % 180u) == 0) {
        poll_save();
    }
}

static const retro_core_api_t g_api = {
    .abi_version = RETRO_CORE_ABI_VERSION,
    .struct_size = sizeof(retro_core_api_t),
    .id = "smsplus",
    .name = "SMS Plus",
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
