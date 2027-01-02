#include "gba_runner.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "board_pins.h"
#include "buttons.h"
#include "cheats.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "rom_pack.h"
#include "save.h"
#include "screenshots.h"

#include "types.h"
#include "gba.h"
#include "globals.h"
#include "memory.h"
#include "sound.h"

// gba.cpp defines these with C linkage (ESP_PLATFORM section).
extern "C" {
extern uint32_t espgba_idle_pc;
extern uint32_t espgba_hle_pc;
extern uint32_t espgba_hle_pc2;
extern void espgba_hle_scan(void);
extern int espgba_aot_arm(const char *code);
extern void espgba_renderer_wait_idle(void);
extern int espgba_simd_selftest(void);
}

// gbaover.cpp defines this with ordinary C++ linkage.
extern uint32_t espgba_rom_size;
extern void load_image_preferences(void);
extern bool fs_draw;
extern int renderfunc_mode;
extern int renderfunc_type;

static const char *TAG = "gba";

static st7735_t *s_disp;
static volatile int s_frame_drawn;
static int s_src_x[160];
static int s_src_y[107];
/* Direct scanline presentation: the renderer worker samples its final
 * internal scanline straight into a double-buffered 160x107 DMA band,
 * eliminating the PSRAM full-frame write + readback round trip. */
static uint16_t *s_game_buf[2];
static uint16_t *s_reserved_band;
static int s_game_back;
static bool s_direct_video;
static bool s_scale2x;
static int8_t s_vc_to_dy[160];
static volatile uint32_t s_audio_samples;
static uint16_t *s_shot_frame;
static int s_shot_w;
static int s_shot_h;

/* Latched fast-forward mode: skips the real-time audio pacing and renders
 * every 4th emulated frame so the CPU is not tied to the 60 Hz display.
 * Stored in NVS so the toggle survives a reboot. */
static volatile bool s_fast_forward;

#define FF_NVS_NAMESPACE "espgba"
#define FF_NVS_KEY "ff"
#define FF_FRAMESKIP 3  /* draw one frame in four (fs_type_b = 3) */

static void set_err(char *err, size_t err_len, const char *msg)
{
    if (err != NULL && err_len > 0) {
        snprintf(err, err_len, "%s", msg);
    }
}

/* Called by the core's render worker (core 1) once per scanline. -2 means
 * direct presentation is disabled (fall back to the PSRAM pix path), -1 means
 * this source row is not shown by the 160x107 downscale, and >=0 is the
 * destination row in the 160x107 band. */
extern "C" int espgba_video_line_dy(int vc)
{
    if (!s_direct_video) return -2;
    if ((unsigned)vc >= 160u) return -1;
    return (int)s_vc_to_dy[vc];
}

/* Sample a rendered 240-pixel panel-order RGB565 scanline down to the 160
 * output columns and store it in the active back buffer. The default scale
 * picks source columns (0,2), (3,5), (6,8), ... -- two pixels from every
 * three -- so the inner loop advances the source by 3 and dst by 2. */
extern "C" void espgba_video_present_line_dy(int dy, const uint16_t *src)
{
    if ((unsigned)dy >= 107u) return;
    uint16_t *dst = s_game_buf[s_game_back] + dy * 160;
    const uint16_t *s = src;
    for (int k = 0; k < 80; k++) {
        dst[0] = s[0];
        dst[1] = s[2];
        dst += 2;
        s += 3;
    }
}

/* Called by the core's render worker (core 1) after scanline 159 has been
 * rendered. PIX_BE_565 means pix already holds big-endian RGB565 words, i.e.
 * exactly the byte order the ST7735 expects, so the downscale is a plain u16
 * copy with no byteswap. */
void systemDrawScreen(void)
{
    if (fs_draw && s_disp != NULL && s_disp->fb != NULL && pix != NULL) {
        const int yoff = (128 - 107) / 2;
        if (s_scale2x) {
            /* 480x320 panel: GBA 240x160 maps exactly 2x. Scale the whole
             * frame into the PSRAM framebuffer, then staged-flush it. */
            st7735_flush_wait();
            uint16_t *fb = s_disp->fb;
            for (int sy = 0; sy < 160; sy++) {
                const uint16_t *src = pix + sy * 256;
                uint16_t *d0 = fb + (size_t)(sy * 2) * 480;
                uint16_t *d1 = d0 + 480;
                for (int sx = 0; sx < 240; sx += 2) {
                    uint16_t a = src[sx];
                    uint16_t b = src[sx + 1];
                    int dx = sx * 2;
                    d0[dx] = a;
                    d0[dx + 1] = a;
                    d0[dx + 2] = b;
                    d0[dx + 3] = b;
                    d1[dx] = a;
                    d1[dx + 1] = a;
                    d1[dx + 2] = b;
                    d1[dx + 3] = b;
                }
            }
            if (s_fast_forward) {
                st7735_fill_rect(s_disp, 224, 2, 14, 9, ST_BLACK);
                st7735_draw_text(s_disp, 225, 3, "FF",
                                 ST_YELLOW, ST_BLACK, 1);
            }
            st7735_flush_rows_async(s_disp, 0, 320);
        } else if (s_direct_video) {
            /* Scanlines were already written into the current back buffer as
             * the worker rendered them. Draw the optional FF badge there,
             * then hand that band to DMA; flush_band_async drains the previous
             * frame's DMA before launching and we flip buffers afterwards. */
            uint16_t *back = s_game_buf[s_game_back];
            if (s_fast_forward) {
                uint16_t *saved_fb = s_disp->fb;
                s_disp->fb = back;
                st7735_fill_rect(s_disp, 144, 1, 14, 9, ST_BLACK);
                st7735_draw_text(s_disp, 145, 2, "FF",
                                 ST_YELLOW, ST_BLACK, 1);
                s_disp->fb = saved_fb;
            }
            st7735_flush_band_async(s_disp, back, yoff, 107);
            s_game_back ^= 1;
        } else {
            /* The previous frame may still be draining over SPI DMA from fb;
             * finish it before overwriting the downscaled framebuffer. */
            st7735_flush_wait();
            uint16_t *fb = s_disp->fb;
            for (int dy = 0; dy < 107; dy++) {
                const uint16_t *src = pix + s_src_y[dy] * 256;
                uint16_t *dst = fb + (yoff + dy) * 160;
                for (int dx = 0; dx < 160; dx++) {
                    dst[dx] = src[s_src_x[dx]];
                }
            }
            if (s_fast_forward) {
                const int bx = 144;
                const int by = yoff + 1;
                st7735_fill_rect(s_disp, bx, by, 14, 9, ST_BLACK);
                st7735_draw_text(s_disp, bx + 1, by + 1, "FF",
                                 ST_YELLOW, ST_BLACK, 1);
            }
            st7735_flush_rows_async(s_disp, yoff, 107);
        }
    }
    /* Signal the frame to the emulator loop only after the raster has been
     * drained from the core-1 worker; this also makes the menu/save-state
     * paths see a quiescent renderer at a true frame boundary. */
    __sync_synchronize();
    s_frame_drawn = 1;
}

void systemMessage(const char *fmt, ...)
{
    char buf[240];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    ESP_LOGE(TAG, "%s", buf);
}

void systemOnWriteDataToSoundBuffer(int16_t *finalWave, int length)
{
    if (length > 0) {
        s_audio_samples += (uint32_t)(length / 2);
        audio_write_samples(finalWave, (size_t)length);
    }
    /* The core calls this ~1.7x per emulated frame on core 0, so this gives
     * button debounce a periodic sampling tick while CPULoop is running. */
    (void)buttons_scan();
}

extern "C" void espgba_on_bad_cart(void)
{
    ESP_LOGE(TAG, "bad cart: invalidating flash pack and restarting");
    rom_unmap_image();
    rom_invalidate_flashed();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

/* The 256x160 RGB565 scanout buffer lives in PSRAM. Internal DRAM is far
 * too scarce (the display framebuffer and SD/SPI DMA buffers need it), and
 * the core only writes one 480-byte line per scanline. PSRAM keeps the base
 * 16-byte aligned for the PIE conversion stores; each row stride is 512 bytes
 * so every scanline is aligned too. */
bool gba_runner_alloc_pix(void)
{
    if (pix != NULL) {
        return true;
    }
    const size_t pix_bytes = 2u * 256u * 160u;
    uint16_t *p = (uint16_t *)heap_caps_aligned_alloc(
        16, pix_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = (uint16_t *)heap_caps_aligned_alloc(
            16, pix_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (p == NULL) {
        ESP_LOGE(TAG, "no memory for pix (%u bytes)", (unsigned)pix_bytes);
        return false;
    }
    memset(p, 0, pix_bytes);
    pix = p;
    ESP_LOGI(TAG, "pix ready: %p (%u bytes, 16-byte aligned)", pix,
             (unsigned)pix_bytes);
    return true;
}

static bool alloc_core_buffers(char *err, size_t err_len)
{
    if (vram == NULL) {
        /* vram is the hottest buffer, so try internal SRAM first. */
        vram = (uint8_t *)heap_caps_malloc(0x20000,
                                           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (vram == NULL) {
            vram = (uint8_t *)malloc(0x20000);
        }
    }
    if (workRAM == NULL) {
        workRAM = (uint8_t *)malloc(0x40000);
    }
    if (bios == NULL) {
        bios = (uint8_t *)malloc(0x4000);
    }
    if (libretro_save_buf == NULL) {
        libretro_save_buf = (uint8_t *)malloc(LIBRETRO_SAVE_BUF_LEN);
    }
    if (vram == NULL || workRAM == NULL || bios == NULL ||
        libretro_save_buf == NULL || pix == NULL || rom == NULL) {
        set_err(err, err_len, "Out of memory for GBA core buffers");
        return false;
    }
    ESP_LOGI(TAG, "buffers: vram=%p workRAM=%p bios=%p save=%p pix=%p",
             vram, workRAM, bios, libretro_save_buf, pix);
    return true;
}

static void init_scaling_tables(void)
{
    for (int dx = 0; dx < 160; dx++) {
        int sx = (dx * 240 + 80) / 160;
        if (sx < 0) sx = 0;
        if (sx > 239) sx = 239;
        s_src_x[dx] = sx;
    }
    for (int dy = 0; dy < 107; dy++) {
        int sy = (dy * 160 + 53) / 107;
        if (sy < 0) sy = 0;
        if (sy > 159) sy = 159;
        s_src_y[dy] = sy;
    }
}

void gba_runner_reserve_video(void)
{
    if (s_reserved_band != NULL) return;
#if BOARD_LCD_DRIVER != BOARD_LCD_DRIVER_ST7735
    return; /* 480x320 presentation uses the PSRAM framebuffer path */
#endif
    s_reserved_band = (uint16_t *)heap_caps_malloc(
        160 * 107 * 2,
        MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    if (s_reserved_band != NULL) {
        ESP_LOGI(TAG, "reserved direct video band: %p (%u bytes)",
                 s_reserved_band, (unsigned)(160u * 107u * 2u));
    } else {
        ESP_LOGW(TAG, "direct video band reservation failed");
    }
}

static bool init_direct_video(st7735_t *disp)
{
    if (s_direct_video) return true;
    if (disp == NULL || disp->fb == NULL) return false;
    if (disp->controller != DISPLAY_CTRL_ST7735 ||
        disp->panel_width != 160 || disp->panel_height != 128) {
        ESP_LOGI(TAG, "direct scanline path not used on %ux%u panel",
                 disp->panel_width, disp->panel_height);
        if (s_reserved_band != NULL) {
            free(s_reserved_band);
            s_reserved_band = NULL;
        }
        return false;
    }
    if (disp->fb_external) {
        ESP_LOGI(TAG, "direct scanline path disabled (PSRAM framebuffer)");
        if (s_reserved_band != NULL) {
            free(s_reserved_band);
            s_reserved_band = NULL;
        }
        return false;
    }
    uint16_t *band = s_reserved_band;
    s_reserved_band = NULL;
    if (band == NULL) {
        band = (uint16_t *)heap_caps_malloc(
            160 * 107 * 2,
            MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    }
    if (band == NULL) {
        ESP_LOGW(TAG, "direct scanline path disabled (no internal DMA fb)");
        return false;
    }
    const int yoff = (128 - 107) / 2;
    s_game_buf[0] = disp->fb + yoff * 160;
    s_game_buf[1] = band;
    s_game_back = 0;
    for (int i = 0; i < 160; i++) s_vc_to_dy[i] = -1;
    for (int dy = 0; dy < 107; dy++) {
        int sy = s_src_y[dy];
        if ((unsigned)sy < 160u) s_vc_to_dy[sy] = (int8_t)dy;
    }
    __sync_synchronize();
    s_direct_video = true;
    ESP_LOGI(TAG, "direct scanline path: band=%p (%u bytes)",
             band, (unsigned)(160u * 107u * 2u));
    return true;
}

/* The game band only covers 107 of the panel's 128 rows; full-screen menus
 * paint over the top/bottom bars too. Restore those bars to black once the
 * menu closes so stale menu pixels do not linger around the game image. */
static void clear_game_letterbox(st7735_t *disp)
{
    if (disp == NULL || disp->fb == NULL || s_scale2x) {
        return;
    }
    const int yoff = (128 - 107) / 2;
    const int ybot = yoff + 107;
    st7735_flush_wait();
    st7735_fill_rect(disp, 0, 0, disp->width, yoff, ST_BLACK);
    st7735_fill_rect(disp, 0, ybot, disp->width, disp->height - ybot, ST_BLACK);
    st7735_flush_wait();
    st7735_flush_rows_async(disp, 0, yoff);
    st7735_flush_rows_async(disp, ybot, disp->height - ybot);
}

static void scan_idle_pc(void)
{
    espgba_idle_pc = 1;
    espgba_hle_pc = 1;
    espgba_hle_pc2 = 1;

    static const uint8_t kSpin[10] = {0x91, 0x8b, 0x18, 0x1c, 0x08,
                                      0x40, 0x00, 0x28, 0xfa, 0xd0};
    uint32_t limit = espgba_rom_size;
    if (limit > 0x1000000u) {
        limit = 0x1000000u;
    }
    int matches = 0;
    uint32_t pc = 0;
    for (uint32_t off = 0; off + sizeof(kSpin) <= limit; off += 2) {
        if (rom[off] == kSpin[0] &&
            memcmp(rom + off, kSpin, sizeof(kSpin)) == 0) {
            if (matches == 0) {
                pc = 0x08000000u + off;
            }
            matches++;
        }
    }
    if (matches == 1) {
        espgba_idle_pc = pc;
        ESP_LOGI(TAG, "idle skip PC 0x%08x", (unsigned)pc);
    } else {
        ESP_LOGI(TAG, "idle skip not armed (matches=%d)", matches);
    }

    char key[5] = {0};
    memcpy(key, rom + 0xAC, 4);
    for (int i = 0; i < 4; i++) {
        if ((uint8_t)key[i] < 0x21 || (uint8_t)key[i] > 0x7E) {
            key[i] = '_';
        }
    }
    int aotN = espgba_aot_arm(key);
    if (aotN > 0) {
        ESP_LOGI(TAG, "AOT armed %d blocks for %s", aotN, key);
    }
}

static void load_fast_forward(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(FF_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, FF_NVS_KEY, &v) == ESP_OK) {
            s_fast_forward = (v != 0);
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "fast-forward persisted state: %s",
             s_fast_forward ? "ON" : "OFF");
}

static void store_fast_forward(void)
{
    nvs_handle_t h;
    if (nvs_open(FF_NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, FF_NVS_KEY, s_fast_forward ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void apply_frameskip(void)
{
    SetFrameskip(s_fast_forward ? FF_FRAMESKIP : 0);
}

/* Snapshot the last presented game frame before the pause menu paints over
 * the framebuffer, so the screenshot option always saves gameplay (never the
 * menu overlay). */
static bool snapshot_game_frame(void)
{
    if (s_disp == NULL || s_disp->fb == NULL) {
        return false;
    }
    st7735_flush_wait();
    int w = 0;
    int h = 0;
    const uint16_t *src = NULL;
    if (s_scale2x) {
        w = s_disp->panel_width;
        h = s_disp->panel_height;
        src = s_disp->fb;
    } else if (s_direct_video) {
        /* The direct path alternates two 160x107 bands; the frame just
         * presented is the one not selected for the next frame. */
        w = 160;
        h = 107;
        src = s_game_buf[s_game_back ^ 1];
    } else {
        const int yoff = ((int)s_disp->panel_height - 107) / 2;
        w = s_disp->panel_width;
        h = 107;
        src = s_disp->fb + (size_t)yoff * s_disp->panel_width;
    }
    if (w <= 0 || h <= 0 || src == NULL) {
        return false;
    }
    if (s_shot_frame == NULL) {
        size_t bytes = (size_t)w * (size_t)h * sizeof(uint16_t);
        s_shot_frame = (uint16_t *)heap_caps_malloc(
            bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_shot_frame == NULL) {
            s_shot_frame = (uint16_t *)heap_caps_malloc(
                bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
    }
    if (s_shot_frame == NULL) {
        ESP_LOGE(TAG, "no memory for screenshot snapshot");
        return false;
    }
    memcpy(s_shot_frame, src, (size_t)w * (size_t)h * sizeof(uint16_t));
    s_shot_w = w;
    s_shot_h = h;
    return true;
}

/* ---- In-game pause menu -------------------------------------------------
 * Opened with L+R (L+R+Start still exits immediately). Emulation is stopped
 * at a frame boundary while the menu is up, so state slots and the
 * fast-forward toggle are safe to manipulate. */
enum {
    MI_SLOT = 0,
    MI_SAVE,
    MI_LOAD,
    MI_SCREENSHOT,
    MI_CHEATS,
    MI_FF,
    MI_VOLUME,
    MI_RESUME,
    MI_EXIT,
    MI_COUNT,
};

static void run_cheats_menu(void)
{
    int count = cheatsGroupCount();
    int sel = 0;
    int top = 0;
    const int rows = 6;
    bool dirty = true;

    while (1) {
        if (dirty) {
            st7735_t *d = s_disp;
            st7735_flush_wait();
            st7735_fill_rect(d, 2, 2, 156, 124, ST_DARK);
            st7735_fill_rect(d, 4, 4, 152, 12, ST_BLUE);
            st7735_draw_text(d, 8, 6, "CHEATS", ST_WHITE, ST_BLUE, 1);
            char right[24];
            if (count > 0) {
                snprintf(right, sizeof(right), "%d/%d", sel + 1, count);
                st7735_draw_text(d, 160 - 4 - (int)strlen(right) * 6, 6,
                                 right, ST_WHITE, ST_BLUE, 1);
            }
            if (count == 0) {
                st7735_draw_text(d, 8, 28, "No cheats loaded", ST_YELLOW,
                                 ST_DARK, 1);
                st7735_draw_text(d, 8, 44, "Put a .cht file in:", ST_GRAY,
                                 ST_DARK, 1);
                st7735_draw_text(d, 8, 56, "/sdcard/cheats/", ST_CYAN,
                                 ST_DARK, 1);
                char hint[32];
                const char *path = cheatsFilePath();
                const char *base = strrchr(path, '/');
                base = base ? base + 1 : path;
                snprintf(hint, sizeof(hint), "%.24s", base);
                st7735_draw_text(d, 8, 68, hint, ST_WHITE, ST_DARK, 1);
            } else {
                if (sel < top) {
                    top = sel;
                }
                if (sel >= top + rows) {
                    top = sel - rows + 1;
                }
                for (int r = 0; r < rows; r++) {
                    int idx = top + r;
                    if (idx >= count) {
                        break;
                    }
                    int y = 20 + r * 12;
                    bool hi = (idx == sel);
                    uint16_t bg = hi ? ST_BLUE : ST_DARK;
                    if (hi) {
                        st7735_fill_rect(d, 6, y - 2, 148, 11, ST_BLUE);
                    } else {
                        st7735_fill_rect(d, 6, y - 2, 148, 11, ST_DARK);
                    }
                    char line[32];
                    snprintf(line, sizeof(line), "[%c] %.22s",
                             cheatsGroupEnabled(idx) ? 'x' : ' ',
                             cheatsGroupName(idx));
                    st7735_draw_text(d, 8, y, line, ST_WHITE, bg, 1);
                }
                st7735_draw_text(d, 8, 100, "A:TOGGLE  B:BACK", ST_GREEN,
                                 ST_DARK, 1);
            }
            st7735_flush(d);
            dirty = false;
        }

        button_id_t ev = buttons_scan();
        if (ev == BTN_COUNT) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (ev == BTN_B || ev == BTN_SELECT) {
            return;
        }
        if (count == 0) {
            continue;
        }
        if (ev == BTN_UP) {
            sel = (sel + count - 1) % count;
            dirty = true;
        } else if (ev == BTN_DOWN) {
            sel = (sel + 1) % count;
            dirty = true;
        } else if (ev == BTN_A || ev == BTN_START) {
            cheatsGroupSetEnabled(sel, !cheatsGroupEnabled(sel));
            dirty = true;
        }
    }
}

static void pause_audio_adjust(int delta, char *status,
                               size_t status_len, uint16_t *color)
{
    if (!audio_hardware_available()) {
        snprintf(status, status_len, "Audio unavailable");
        *color = ST_RED;
        return;
    }
    if (!audio_is_enabled()) {
        snprintf(status, status_len, "Enable audio in Settings");
        *color = ST_YELLOW;
        return;
    }
    audio_adjust_volume(delta);
    snprintf(status, status_len, "Volume %d%%", audio_get_volume());
    *color = ST_GREEN;
}

static void draw_pause_menu(int sel, int slot, const char *status,
                            uint16_t status_color)
{
    st7735_t *d = s_disp;
    if (d == NULL || d->fb == NULL) {
        return;
    }
    st7735_flush_wait();
    st7735_fill_rect(d, 2, 2, 156, 124, ST_DARK);
    st7735_fill_rect(d, 4, 4, 152, 12, ST_BLUE);
    st7735_draw_text(d, 8, 6, "GAME MENU", ST_WHITE, ST_BLUE, 1);

    char lines[MI_COUNT][32];
    snprintf(lines[MI_SLOT], sizeof(lines[0]), "Slot %d/%d  [%s]",
             slot, SAVE_STATE_SLOTS, saveStateExists(slot) ? "saved" : "empty");
    snprintf(lines[MI_SAVE], sizeof(lines[0]), "Save state");
    snprintf(lines[MI_LOAD], sizeof(lines[0]), "Load state");
    snprintf(lines[MI_SCREENSHOT], sizeof(lines[0]), "Screenshot");
    snprintf(lines[MI_CHEATS], sizeof(lines[0]), "Cheats (%d)",
             cheatsGroupCount());
    snprintf(lines[MI_FF], sizeof(lines[0]), "Fast-forward: %s",
             s_fast_forward ? "ON" : "OFF");
    if (!audio_hardware_available()) {
        snprintf(lines[MI_VOLUME], sizeof(lines[0]), "Volume: N/A");
    } else if (!audio_is_enabled()) {
        snprintf(lines[MI_VOLUME], sizeof(lines[0]), "Volume: OFF");
    } else {
        snprintf(lines[MI_VOLUME], sizeof(lines[0]), "Volume: %d%%",
                 audio_get_volume());
    }
    snprintf(lines[MI_RESUME], sizeof(lines[0]), "Resume");
    snprintf(lines[MI_EXIT], sizeof(lines[0]), "Save & Exit");

    for (int i = 0; i < MI_COUNT; i++) {
        int y = 17 + i * 9;
        uint16_t bg = (i == sel) ? ST_BLUE : ST_DARK;
        if (i == sel) {
            st7735_fill_rect(d, 6, y, 148, 9, ST_BLUE);
        } else {
            st7735_fill_rect(d, 6, y, 148, 9, ST_DARK);
        }
        st7735_draw_text(d, 10, y + 1, lines[i], ST_WHITE, bg, 1);
    }

    if (status != NULL && status[0] != 0) {
        char line[26];
        size_t n = strlen(status);
        if (n > sizeof(line) - 1) {
            n = sizeof(line) - 1;
        }
        memcpy(line, status, n);
        line[n] = 0;
        st7735_fill_rect(d, 4, 100, 152, 10, ST_DARK);
        st7735_draw_text(d, 4, 101, line, status_color, ST_DARK, 1);
    } else {
        st7735_fill_rect(d, 4, 100, 152, 10, ST_DARK);
    }
    st7735_draw_text(d, 4, 117, "UP/DN L/R A:OK B:BACK",
                     ST_GREEN, ST_DARK, 1);
    st7735_flush(d);
}

static void run_pause_menu(void)
{
    int sel = MI_SLOT;
    int slot = 1;
    char status[48] = "";
    uint16_t status_color = ST_GRAY;
    bool snap_ok = snapshot_game_frame();

    bool dirty = true;
    while (1) {
        if (dirty) {
            draw_pause_menu(sel, slot, status, status_color);
            dirty = false;
        }
        button_id_t ev = buttons_scan();
        if (ev == BTN_COUNT) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        ESP_LOGI(TAG, "menu button: %s", button_name(ev));

        if (ev == BTN_B || ev == BTN_SELECT) {
            return;
        }
        if (ev == BTN_UP) {
            sel = (sel + MI_COUNT - 1) % MI_COUNT;
            dirty = true;
            continue;
        }
        if (ev == BTN_DOWN) {
            sel = (sel + 1) % MI_COUNT;
            dirty = true;
            continue;
        }
        if (ev == BTN_LEFT || ev == BTN_RIGHT) {
            int dir = (ev == BTN_RIGHT) ? 1 : -1;
            if (sel == MI_SLOT) {
                slot = ((slot - 1 + dir + SAVE_STATE_SLOTS) %
                        SAVE_STATE_SLOTS) + 1;
                status[0] = 0;
                dirty = true;
            } else if (sel == MI_FF) {
                s_fast_forward = !s_fast_forward;
                apply_frameskip();
                store_fast_forward();
                snprintf(status, sizeof(status), "Fast-forward %s",
                         s_fast_forward ? "ON" : "OFF");
                status_color = ST_GREEN;
                dirty = true;
            } else if (sel == MI_VOLUME) {
                pause_audio_adjust(dir * 5, status, sizeof(status),
                                   &status_color);
                dirty = true;
            }
            continue;
        }
        if (ev != BTN_A && ev != BTN_START) {
            continue;
        }

        switch (sel) {
        case MI_SLOT:
            slot = (slot % SAVE_STATE_SLOTS) + 1;
            status[0] = 0;
            dirty = true;
            break;

        case MI_SAVE: {
            snprintf(status, sizeof(status), "Saving slot %d...", slot);
            status_color = ST_YELLOW;
            draw_pause_menu(sel, slot, status, status_color);
            char err[64] = {0};
            bool ok = saveStateSave(slot, err, sizeof(err));
            if (ok) {
                snprintf(status, sizeof(status), "Saved slot %d", slot);
                status_color = ST_GREEN;
            } else {
                snprintf(status, sizeof(status), "%s",
                         err[0] ? err : "Save failed");
                status_color = ST_RED;
            }
            dirty = true;
            break;
        }

        case MI_LOAD: {
            if (!saveStateExists(slot)) {
                snprintf(status, sizeof(status), "Slot %d is empty", slot);
                status_color = ST_YELLOW;
                dirty = true;
                break;
            }
            snprintf(status, sizeof(status), "Loading slot %d...", slot);
            status_color = ST_YELLOW;
            draw_pause_menu(sel, slot, status, status_color);
            char err[64] = {0};
            bool ok = saveStateLoad(slot, err, sizeof(err));
            if (!ok) {
                snprintf(status, sizeof(status), "%s",
                         err[0] ? err : "Load failed");
                status_color = ST_RED;
                dirty = true;
                break;
            }
            snprintf(status, sizeof(status), "Loaded slot %d", slot);
            status_color = ST_GREEN;
            draw_pause_menu(sel, slot, status, status_color);
            vTaskDelay(pdMS_TO_TICKS(350));
            return;
        }

        case MI_SCREENSHOT: {
            snprintf(status, sizeof(status), "Saving screenshot...");
            status_color = ST_YELLOW;
            draw_pause_menu(sel, slot, status, status_color);
            char name[64] = "";
            char serr[64] = "";
            bool ok = false;
            if (!snap_ok) {
                snprintf(serr, sizeof(serr), "No frame captured");
            } else {
                ok = screenshot_save_bmp(s_shot_frame, s_shot_w, s_shot_h,
                                         name, sizeof(name), serr,
                                         sizeof(serr));
            }
            if (ok) {
                snprintf(status, sizeof(status), "Saved %.18s", name);
                status_color = ST_GREEN;
                ESP_LOGI(TAG, "screenshot saved: %s", name);
            } else {
                snprintf(status, sizeof(status), "%s",
                         serr[0] ? serr : "Screenshot failed");
                status_color = ST_RED;
                ESP_LOGE(TAG, "screenshot failed: %s",
                         serr[0] ? serr : "unknown");
            }
            dirty = true;
            break;
        }

        case MI_CHEATS:
            run_cheats_menu();
            status[0] = 0;
            dirty = true;
            break;

        case MI_FF:
            s_fast_forward = !s_fast_forward;
            apply_frameskip();
            store_fast_forward();
            snprintf(status, sizeof(status), "Fast-forward %s",
                     s_fast_forward ? "ON" : "OFF");
            status_color = ST_GREEN;
            dirty = true;
            break;

        case MI_VOLUME:
            pause_audio_adjust(5, status, sizeof(status), &status_color);
            dirty = true;
            break;

        case MI_RESUME:
            return;

        case MI_EXIT:
            ESP_LOGI(TAG, "menu exit: flushing save and restarting");
            saveFlush();
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
            return;

        default:
            break;
        }
    }
}

static uint64_t read_joy(void)
{
    (void)buttons_scan();
    uint64_t j = 0;
    if (button_is_down(BTN_A))      j |= 1u << 0;
    if (button_is_down(BTN_B))      j |= 1u << 1;
    if (button_is_down(BTN_SELECT)) j |= 1u << 2;
    if (button_is_down(BTN_START))  j |= 1u << 3;
    if (button_is_down(BTN_RIGHT))  j |= 1u << 4;
    if (button_is_down(BTN_LEFT))   j |= 1u << 5;
    if (button_is_down(BTN_UP))     j |= 1u << 6;
    if (button_is_down(BTN_DOWN))   j |= 1u << 7;
    if (button_is_down(BTN_R))      j |= 1u << 8;
    if (button_is_down(BTN_L))      j |= 1u << 9;
    return j;
}

static void emu_run_frame(void)
{
    s_frame_drawn = 0;
    while (!s_frame_drawn) {
        CPULoop();
    }
}

bool gba_runner_run(st7735_t *disp, const char *rom_name,
                    gba_progress_cb_t cb, void *ctx,
                    char *err, size_t err_len)
{
    if (disp == NULL || rom_name == NULL) {
        set_err(err, err_len, "Invalid launch parameters");
        return false;
    }
    s_disp = disp;
    /* Bring up the optional audio hardware before large emulator buffers
     * fragment internal RAM. Failure leaves audio silent. */
    audio_init();
    /* Allocate the direct-presentation band only when a game actually
     * starts, so the WiFi portal can use the internal DMA pool while idle. */
    gba_runner_reserve_video();

    if (!gba_runner_alloc_pix()) {
        set_err(err, err_len, "No internal DMA memory for video");
        return false;
    }
    {
        int mm = espgba_simd_selftest();
        ESP_LOGI(TAG, "PIE SIMD 555->565 self-test: %d mismatches / 32768", mm);
    }

    if (!rom_pack_prepare(rom_name, cb, ctx, err, err_len)) {
        return false;
    }

    const uint8_t *mapped = NULL;
    uint32_t mapped_pages = 0;
    if (!rom_map_image(&mapped, &mapped_pages, err, err_len)) {
        return false;
    }
    rom = (uint8_t *)mapped;
    espgba_rom_size = mapped_pages * 65536u;
    if (rom[0xB2] != 0x96) {
        rom_unmap_image();
        rom = NULL;
        set_err(err, err_len, "Mapped ROM has invalid GBA header");
        return false;
    }
    ESP_LOGI(TAG, "ROM mapped: title='%.12s' code='%.4s' pages=%u",
             (const char *)(rom + 0xA0), (const char *)(rom + 0xAC),
             (unsigned)mapped_pages);

    if (!alloc_core_buffers(err, err_len)) {
        rom_unmap_image();
        rom = NULL;
        return false;
    }

    init_scaling_tables();
    s_direct_video = false;
    s_scale2x = disp->controller == DISPLAY_CTRL_ST7796S &&
                disp->panel_width == 480 && disp->panel_height == 320;
    if (s_scale2x) {
        ESP_LOGI(TAG, "video mode: 480x320 2x nearest (PSRAM framebuffer)");
    } else {
        init_direct_video(disp);
    }

    /* Clear the panel before starting the renderer worker. */
    st7735_fill(disp, ST_BLACK);
    st7735_flush(disp);

    cpuSaveType = 0;
    flashSize = 0x10000;
    enableRtc = false;
    mirroringEnable = false;

    if (!CPUSetupBuffers()) {
        rom_unmap_image();
        rom = NULL;
        set_err(err, err_len, "Core buffer setup failed");
        return false;
    }
    CPUInit(NULL, false);
    load_image_preferences();
    CPUReset();

    ThreadedRendererStart();

    soundSetSampleRate(AUDIO_SAMPLE_RATE);
    soundReset();
    rtcEnable(true);
    flashSetSize(flashSize);
    load_fast_forward();
    apply_frameskip();

    saveInit(rom_name);
    saveStateInit(rom_name);
    cheatsInit(rom_name);
    scan_idle_pc();

    ESP_LOGI(TAG, "emulator started: %s", rom_name);

    int64_t limit_base_us = 0;
    uint32_t limit_base_samp = 0;
    uint32_t frame_count = 0;

    bool lr_prev = false;
    while (1) {
        (void)buttons_scan();
        bool lr_now = button_is_down(BTN_L) && button_is_down(BTN_R);
        if (lr_now && button_is_down(BTN_START)) {
            ESP_LOGI(TAG, "exit combo pressed: flushing save and restarting");
            saveFlush();
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }
        if (lr_now && !lr_prev) {
            ESP_LOGI(TAG, "menu combo pressed");
            espgba_renderer_wait_idle();
            run_pause_menu();
            clear_game_letterbox(s_disp);
            lr_prev = button_is_down(BTN_L) && button_is_down(BTN_R);
            limit_base_us = 0;
            continue;
        }
        lr_prev = lr_now;

        joy = read_joy();
        UpdateJoypad();

        emu_run_frame();
        saveTick();

        /* Dry the m4a mixer's reverb pass: zero SoundInfo->reverb each frame
         * when the Smsh structure is present in IWRAM. */
        uint32_t sip;
        memcpy(&sip, internalRAM + 0x7FF0, 4);
        if ((sip >> 24) == 0x03) {
            uint32_t id;
            memcpy(&id, internalRAM + (sip & 0x7FFF), 4);
            if ((id | 1u) == 0x68736D53u || (id | 1u) == 0x68736D55u) {
                internalRAM[(sip + 5) & 0x7FFF] = 0;
            }
        }

        if (espgba_hle_pc == 1u && (frame_count % 300u) == 60u) {
            espgba_hle_scan();
        }

        /* Pace on emulated audio samples (AUDIO_SAMPLE_RATE stereo pairs per
         * second), not on loop iterations: one emu_run_frame() may cover
         * several frames when the render worker is behind and dropping
         * frames. In latched fast-forward mode the clock is removed entirely. */
        if (!s_fast_forward) {
            int64_t now = esp_timer_get_time();
            uint32_t samp = s_audio_samples;
            int64_t target = limit_base_us +
                (int64_t)(samp - limit_base_samp) * 1000000 / AUDIO_SAMPLE_RATE;
            if (limit_base_us == 0 || now > target + 50000) {
                limit_base_us = now;
                limit_base_samp = samp;
            } else if (now < target) {
                while (target - esp_timer_get_time() > 12000) {
                    vTaskDelay(1);
                }
                while (esp_timer_get_time() < target) {
                }
            }
        } else {
            /* Keep the pacing reference fresh so turning FF off resumes at
             * real-time speed immediately instead of bursting a backlog. */
            limit_base_us = 0;
        }
        frame_count++;
    }
    return true;
}
