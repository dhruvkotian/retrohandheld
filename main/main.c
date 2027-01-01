#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "board_pins.h"
#include "buttons.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gba_runner.h"
#include "nvs_flash.h"
#include "qr.h"
#include "rom_pack.h"
#include "sd_card.h"
#include "st7735.h"
#include "touch.h"
#include "wifi_portal.h"

static const char *TAG = "retro";

static st7735_t s_disp;
static rom_list_t *s_roms;
static sdmmc_card_t *s_card;
static esp_err_t s_sd_err = ESP_FAIL;
static bool s_sd_mounted;

typedef enum {
    SCREEN_MENU = 0,
    SCREEN_DETAIL,
    SCREEN_LAUNCH,
    SCREEN_SD_ERROR,
    SCREEN_PORTAL,
} screen_t;

static screen_t s_screen = SCREEN_MENU;
static int s_selected = 0;
static int s_top = 0;
static char s_launch_err[96];
static bool s_touch_down;

static wifi_portal_status_t s_portal_cache;
static bool s_portal_cache_valid;
static uint32_t s_portal_last_gen;
static uint32_t s_anim_phase;

#define TOUCH_BAR_H 24
#define ANIM_INTERVAL_MS 110

typedef struct {
    const char *wide;
    const char *compact;
    bool primary;
} touch_btn_t;

static const touch_btn_t k_menu_btns[] = {
    {"UP", "UP", false}, {"DOWN", "DN", false}, {"OPEN", "A", true},
    {"RESCAN", "B", false}, {"WIFI", "L", false},
};
static const touch_btn_t k_detail_btns[] = {
    {"PLAY", "A", true}, {"BACK", "B", false},
};
static const touch_btn_t k_launch_btns[] = {
    {"BACK", "B", false},
};
static const touch_btn_t k_sd_error_btns[] = {
    {"RETRY", "A", true}, {"WIFI", "L", false},
};
static const touch_btn_t k_portal_btns[] = {
    {"EXIT", "B", true}, {"RESCAN", "A", false},
};

#define UI_HEADER_H 18
#define UI_LIST_TOP 22

#define UI_BG_TOP     RGB565(7, 11, 26)
#define UI_BG_BOT     RGB565(14, 26, 54)
#define UI_CARD       RGB565(13, 21, 43)
#define UI_BAR        RGB565(8, 14, 31)
#define UI_BORDER     RGB565(34, 57, 99)
#define UI_TRACK      RGB565(7, 13, 28)
#define UI_SELECT     RGB565(30, 86, 178)
#define UI_SELECT_EDGE RGB565(96, 172, 255)
#define UI_BTN        RGB565(23, 38, 68)
#define UI_BTN_EDGE   RGB565(42, 68, 114)
#define UI_ACCENT     RGB565(64, 156, 255)
#define UI_CYAN       RGB565(104, 220, 255)
#define UI_TEXT       RGB565(236, 242, 255)
#define UI_MUTED      RGB565(138, 158, 196)
#define UI_GREEN      RGB565(64, 220, 142)
#define UI_RED        RGB565(255, 96, 112)
#define UI_YELLOW     RGB565(255, 208, 96)

static int menu_row_height(void)
{
    if (!touch_available()) {
        return 14;
    }
    return s_disp.width < 200 ? 17 : 18;
}

static int content_bottom(void)
{
    return (int)s_disp.height - (touch_available() ? TOUCH_BAR_H : 14) - 2;
}

static int visible_rows(void)
{
    int rows;
    if (touch_available()) {
        rows = (content_bottom() - UI_LIST_TOP) / menu_row_height();
    } else {
        rows = ((int)s_disp.height - 44) / 14 + 1;
    }
    if (rows < 3) {
        rows = 3;
    }
    if (rows > 10) {
        rows = 10;
    }
    return rows;
}

/* PS3 XMB-inspired animated dark blue wave background. */
static void draw_background(void)
{
    static const int8_t wave[64] = {
        0, 6, 12, 19, 24, 30, 36, 41, 45, 49, 53, 56, 59, 61, 63, 64,
        64, 64, 63, 61, 59, 56, 53, 49, 45, 41, 36, 30, 24, 19, 12, 6,
        0, -6, -12, -19, -24, -30, -36, -41, -45, -49, -53, -56, -59, -61,
        -63, -64, -64, -64, -63, -61, -59, -56, -53, -49, -45, -41, -36,
        -30, -24, -19, -12, -6
    };
    int w = (int)s_disp.width;
    int h = (int)s_disp.height;
    int p = (int)(s_anim_phase & 63);

    for (int y = 0; y < h; y += 4) {
        int t = (y * 255) / (h > 0 ? h : 1);
        int r = 7 + (11 * t) / 255;
        int g = 11 + (23 * t) / 255;
        int b = 26 + (48 * t) / 255;
        st7735_fill_rect(&s_disp, 0, y, w, 4, RGB565(r, g, b));
    }

    static const int8_t base_off[3] = {0, 11, 22};
    static const int8_t amp[3] = {11, 8, 6};
    static const int8_t thick[3] = {4, 3, 3};
    static const int8_t phase_off[3] = {0, 23, 43};
    const uint16_t colors[3] = {
        RGB565(24, 62, 132),
        RGB565(28, 112, 196),
        RGB565(86, 58, 156),
    };
    int base0 = (h * 45) / 100;
    for (int r = 0; r < 3; r++) {
        int base = base0 + base_off[r] +
                   (wave[(p / 2 + r * 17) & 63] * 3) / 64;
        int th = thick[r];
        for (int x = 0; x < w; x++) {
            int idx = ((x / 2) + p + phase_off[r]) & 63;
            int y = base + (wave[idx] * amp[r]) / 64;
            if (y >= 0 && y + th <= h) {
                st7735_fill_rect(&s_disp, x, y, 1, th, colors[r]);
            }
        }
    }
}

static void draw_card(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    st7735_blend_rect(&s_disp, x, y, w, h, RGB565(7, 12, 28), 190);
    st7735_fill_rect(&s_disp, x, y, w, 1, UI_BORDER);
    st7735_fill_rect(&s_disp, x, y + h - 1, w, 1, UI_TRACK);
}

/* Animated screens only change in the wave band; leave the static header,
 * footer, and outer card pixels on the panel and flush just that band. */
static bool s_anim_partial;
static void anim_band(int *y0, int *y1)
{
    int h = (int)s_disp.height;
    int base0 = (h * 45) / 100;
    int a = base0 - 14;
    int b = base0 + 40;
    if (a < 0) a = 0;
    if (b > h) b = h;
    *y0 = a;
    *y1 = b;
}
static void present_screen(void)
{
    if (s_anim_partial && s_disp.ui_scale > 0) {
        int y0, y1;
        anim_band(&y0, &y1);
        if (y1 > y0) {
            st7735_flush_rows(&s_disp, y0 * s_disp.ui_scale,
                              (y1 - y0) * s_disp.ui_scale);
            s_anim_partial = false;
            return;
        }
    }
    st7735_flush(&s_disp);
}

static void ui_draw_text(int x, int y, const char *text,
                         uint16_t fg, uint16_t bg, int scale)
{
    (void)bg;
    st7735_draw_text_trans(&s_disp, x, y, text, fg, scale);
}

static void draw_clipped_text(int x, int y, int max_chars,
                              const char *text, uint16_t fg, uint16_t bg)
{
    if (max_chars <= 0 || text == NULL) {
        return;
    }
    char buf[72];
    int n = (int)strlen(text);
    if (n > max_chars) {
        n = max_chars;
    }
    if (n > (int)sizeof(buf) - 1) {
        n = (int)sizeof(buf) - 1;
    }
    memcpy(buf, text, (size_t)n);
    buf[n] = '\0';
    ui_draw_text( x, y, buf, fg, bg, 1);
}

static void draw_header(const char *title, const char *right)
{
    int w = (int)s_disp.width;
    st7735_fill_rect(&s_disp, 0, 0, w, UI_HEADER_H, UI_BG_TOP);
    st7735_fill_rect(&s_disp, 0, UI_HEADER_H - 1, w, 1, UI_BORDER);
    st7735_fill_rect(&s_disp, 4, 4, 3, 10, UI_ACCENT);
    st7735_fill_rect(&s_disp, 5, 5, 1, 8, UI_CYAN);
    ui_draw_text( 11, 5, title, UI_TEXT, UI_BG_TOP, 1);
    if (right != NULL) {
        int len = (int)strlen(right);
        int x = w - 4 - len * 6;
        if (x > (int)strlen(title) * 6 + 18) {
            ui_draw_text( x, 5, right, UI_CYAN, UI_BG_TOP, 1);
        }
    }
}

static void draw_footer(const char *text)
{
    int h = (int)s_disp.height;
    st7735_fill_rect(&s_disp, 0, h - 14, s_disp.width, 14, UI_BAR);
    st7735_fill_rect(&s_disp, 0, h - 14, s_disp.width, 1, UI_BORDER);
    ui_draw_text( 4, h - 11, text, UI_MUTED, UI_BAR, 1);
}

static int touch_bar_button_w(int count)
{
    int gap = 3;
    int margin = 4;
    int avail = (int)s_disp.width - margin * 2 - (count - 1) * gap;
    int w = avail / count;
    if (w < 10) {
        w = 10;
    }
    return w;
}

static void draw_touch_bar(const touch_btn_t *btns, int count)
{
    if (!touch_available() || count <= 0) {
        return;
    }
    int w = (int)s_disp.width;
    int h = (int)s_disp.height;
    int top = h - TOUCH_BAR_H;
    st7735_fill_rect(&s_disp, 0, top, w, TOUCH_BAR_H, UI_BAR);
    st7735_fill_rect(&s_disp, 0, top, w, 1, UI_BORDER);
    int bw = touch_bar_button_w(count);
    int bh = TOUCH_BAR_H - 8;
    int by = top + 4;
    bool compact = w < 210;
    for (int i = 0; i < count; i++) {
        int bx = 4 + i * (bw + 3);
        uint16_t fill = btns[i].primary ? RGB565(38, 108, 214) : UI_BTN;
        uint16_t edge = btns[i].primary ? UI_SELECT_EDGE : UI_BTN_EDGE;
        st7735_fill_rect(&s_disp, bx, by, bw, bh, fill);
        st7735_fill_rect(&s_disp, bx, by, bw, 1, edge);
        st7735_fill_rect(&s_disp, bx, by + bh - 1, bw, 1, UI_TRACK);
        const char *lbl = compact ? btns[i].compact : btns[i].wide;
        int len = (int)strlen(lbl);
        int tx = bx + (bw - len * 6) / 2;
        if (tx < bx + 1) {
            tx = bx + 1;
        }
        ui_draw_text( tx, by + 4, lbl, UI_TEXT, fill, 1);
    }
}

static int touch_bar_hit(int x, int y, int count)
{
    if (!touch_available() || count <= 0) {
        return -1;
    }
    int top = (int)s_disp.height - TOUCH_BAR_H;
    if (y < top) {
        return -1;
    }
    int bw = touch_bar_button_w(count);
    for (int i = 0; i < count; i++) {
        int bx = 4 + i * (bw + 3);
        if (x >= bx && x < bx + bw) {
            return i;
        }
    }
    return -1;
}

static void rom_display_name(const char *file, char *out, size_t out_len)
{
    size_t n = strlen(file);
    if (n > 4) {
        const char *ext = file + n - 4;
        if (ext[0] == '.' &&
            (ext[1] == 'g' || ext[1] == 'G') &&
            (ext[2] == 'b' || ext[2] == 'B') &&
            (ext[3] == 'a' || ext[3] == 'A')) {
            n -= 4;
        }
    }
    if (n >= out_len) {
        if (out_len >= 4) {
            memcpy(out, file, out_len - 4);
            out[out_len - 4] = '.';
            out[out_len - 3] = '.';
            out[out_len - 2] = '.';
            out[out_len - 1] = '\0';
        } else {
            out[0] = '\0';
        }
    } else {
        memcpy(out, file, n);
        out[n] = '\0';
    }
}

static void draw_wrapped_text(int x, int y, int max_chars,
                              const char *text, uint16_t fg, uint16_t bg,
                              int max_y)
{
    int len = (int)strlen(text);
    int pos = 0;
    while (pos < len && y + 8 <= max_y) {
        int n = len - pos;
        if (n > max_chars) {
            n = max_chars;
        }
        char line[64];
        if (n > (int)sizeof(line) - 1) {
            n = (int)sizeof(line) - 1;
        }
        memcpy(line, text + pos, (size_t)n);
        line[n] = '\0';
        ui_draw_text( x, y, line, fg, bg, 1);
        pos += n;
        y += 10;
    }
}

static void ensure_selected_visible(void)
{
    int rows = visible_rows();
    if (s_selected < s_top) {
        s_top = s_selected;
    }
    if (s_selected >= s_top + rows) {
        s_top = s_selected - rows + 1;
    }
    if (s_top < 0) {
        s_top = 0;
    }
}

static void draw_menu_screen(void)
{
    int w = (int)s_disp.width;
    draw_background();

    char counter[24] = "";
    if (s_roms->count > 0) {
        snprintf(counter, sizeof(counter), "%d/%d", s_selected + 1,
                 s_roms->count);
    }
    draw_header("GBA LIBRARY", counter);

    int card_y = UI_LIST_TOP - 2;
    int card_h = content_bottom() - card_y;
    draw_card(6, card_y, w - 12, card_h);

    int card_cols = (w - 28) / 6;
    if (card_cols < 8) {
        card_cols = 8;
    }
    if (s_roms->count == 0) {
        int y = card_y + 10;
        draw_clipped_text(14, y, card_cols, "NO .GBA ROMS FOUND",
                          UI_YELLOW, UI_CARD);
        y += 16;
        draw_clipped_text(14, y, card_cols, "Copy ROMs to:",
                          UI_MUTED, UI_CARD);
        y += 11;
        draw_clipped_text(14, y, card_cols, "/sdcard/roms/",
                          UI_CYAN, UI_CARD);
        y += 16;
        draw_clipped_text(14, y, card_cols, "L: WiFi upload",
                          UI_GREEN, UI_CARD);
        if (s_roms->total_gba > s_roms->count) {
            char msg[32];
            snprintf(msg, sizeof(msg), "Showing first %d ROMs", MAX_ROMS);
            y += 15;
            draw_clipped_text(14, y, card_cols, msg, UI_RED, UI_CARD);
        }
    } else {
        ensure_selected_visible();
        int rows = visible_rows();
        int row_h = menu_row_height();
        int label_cols = (w - 23 - 9) / 6;
        if (label_cols < 8) {
            label_cols = 8;
        }
        if (label_cols > 50) {
            label_cols = 50;
        }
        for (int row = 0; row < rows; row++) {
            int idx = s_top + row;
            if (idx >= s_roms->count) {
                break;
            }
            int y = UI_LIST_TOP + row * row_h;
            int rh = row_h - 2;
            bool hi = (idx == s_selected);
            uint16_t bg = UI_CARD;
            if (hi) {
                st7735_blend_rect(&s_disp, 8, y, w - 16, rh, UI_SELECT, 225);
                st7735_fill_rect(&s_disp, 8, y, 3, rh, UI_CYAN);
                st7735_fill_rect(&s_disp, 11, y, w - 19, 1,
                                 UI_SELECT_EDGE);
                bg = UI_SELECT;
            }
            int iy = y + (rh - 6) / 2;
            uint16_t icol = hi ? UI_CYAN : UI_ACCENT;
            st7735_fill_rect(&s_disp, 14, iy, 6, 6, icol);
            st7735_fill_rect(&s_disp, 16, iy + 4, 2, 2, bg);
            char label[64];
            rom_display_name(s_roms->items[idx].name, label,
                             (size_t)label_cols + 1);
            int ty = y + (rh - 8) / 2;
            ui_draw_text( 23, ty, label, UI_TEXT, bg, 1);
        }
    }

    if (touch_available()) {
        draw_touch_bar(k_menu_btns, 5);
    } else {
        draw_footer("UP/DN A:OPEN L:WIFI");
    }
    present_screen();
}

static void draw_detail_screen(void)
{
    int w = (int)s_disp.width;
    draw_background();

    const rom_entry_t *rom = NULL;
    if (s_roms->count > 0) {
        rom = &s_roms->items[s_selected];
    }
    draw_header("ROM DETAIL", rom != NULL
                                  ? (rom->from_flash ? "FLASH" : "SD")
                                  : NULL);

    int top = UI_LIST_TOP - 2;
    int card_h = content_bottom() - top;
    draw_card(6, top, w - 12, card_h);
    int cols = (w - 28) / 6;
    if (cols < 8) {
        cols = 8;
    }

    if (rom == NULL) {
        draw_clipped_text(14, top + 12, cols, "No ROM selected",
                          UI_RED, UI_CARD);
    } else {
        int y = top + 8;
        draw_clipped_text(14, y, cols, "FILE", UI_MUTED, UI_CARD);
        y += 11;

        char line1[64], line2[64];
        size_t n = strlen(rom->name);
        size_t take = n > (size_t)cols ? (size_t)cols : n;
        memcpy(line1, rom->name, take);
        line1[take] = '\0';
        line2[0] = '\0';
        if (n > take) {
            size_t rest = n - take;
            if (rest > (size_t)cols) {
                rest = (size_t)cols;
            }
            memcpy(line2, rom->name + take, rest);
            line2[rest] = '\0';
        }
        ui_draw_text( 14, y, line1, UI_TEXT, UI_CARD, 1);
        y += 10;
        if (line2[0]) {
            ui_draw_text( 14, y, line2, UI_TEXT, UI_CARD, 1);
            y += 10;
        }
        y += 4;
        st7735_fill_rect(&s_disp, 14, y, w - 28, 1, UI_BORDER);
        y += 6;

        draw_clipped_text(14, y, 8, "SIZE", UI_MUTED, UI_CARD);
        char size_line[40];
        snprintf(size_line, sizeof(size_line), "%lu KB",
                 (unsigned long)((rom->size + 1023u) / 1024u));
        int vx = w - 14 - (int)strlen(size_line) * 6;
        if (vx > 64) {
            ui_draw_text( vx, y, size_line, UI_TEXT, UI_CARD, 1);
        }
        y += 12;

        draw_clipped_text(14, y, 8, "STORAGE", UI_MUTED, UI_CARD);
        const char *store = rom->from_flash ? "internal flash" : "microSD";
        uint16_t scolor = rom->from_flash ? UI_YELLOW : UI_GREEN;
        vx = w - 14 - (int)strlen(store) * 6;
        if (vx > 66) {
            ui_draw_text( vx, y, store, scolor, UI_CARD, 1);
        }
        y += 14;
        draw_wrapped_text(14, y, cols, "First play packs to flash",
                          UI_MUTED, UI_CARD, content_bottom() - 6);
    }

    if (touch_available()) {
        draw_touch_bar(k_detail_btns, 2);
    } else {
        draw_footer("B: BACK  A: PLAY");
    }
    present_screen();
}

static void draw_progress_screen(const char *label, int pct)
{
    int w = (int)s_disp.width;
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    draw_background();
    draw_header("LOADING", NULL);

    int top = s_disp.height >= 150 ? 36 : 22;
    int card_h = s_disp.height >= 150 ? 76 : 70;
    draw_card(6, top, w - 12, card_h);
    int cols = (w - 28) / 6;
    if (cols < 8) {
        cols = 8;
    }
    int y = top + 8;
    if (s_roms->count > 0) {
        char title[25];
        rom_display_name(s_roms->items[s_selected].name, title, sizeof(title));
        draw_clipped_text(14, y, cols, title, UI_CYAN, UI_CARD);
    }
    y += 14;
    draw_clipped_text(14, y, cols, label != NULL ? label : "Working...",
                      UI_TEXT, UI_CARD);

    int bar_x = 14, bar_w = w - 28, bar_h = 10;
    int bar_y = top + 42;
    st7735_fill_rect(&s_disp, bar_x, bar_y, bar_w, bar_h, UI_TRACK);
    st7735_fill_rect(&s_disp, bar_x, bar_y, bar_w, 1, UI_BORDER);
    int fill = (bar_w * pct) / 100;
    if (fill > 0) {
        st7735_fill_rect(&s_disp, bar_x, bar_y + 1, fill, bar_h - 1,
                         UI_GREEN);
    }

    char pct_buf[8];
    snprintf(pct_buf, sizeof(pct_buf), "%d%%", pct);
    ui_draw_text( 14, top + 56, pct_buf, UI_GREEN, UI_CARD, 1);

    draw_footer("PLEASE WAIT");
    present_screen();
}

static void launch_progress_cb(const char *label, int pct, void *ctx)
{
    (void)ctx;
    draw_progress_screen(label, pct);
}

static void draw_launch_screen(void)
{
    int w = (int)s_disp.width;
    draw_background();
    draw_header("LAUNCH FAILED", NULL);

    int top = UI_LIST_TOP - 2;
    draw_card(6, top, w - 12, content_bottom() - top);
    int cols = (w - 28) / 6;
    if (cols < 8) {
        cols = 8;
    }
    int y = top + 8;
    if (s_roms->count > 0) {
        char title[25];
        rom_display_name(s_roms->items[s_selected].name, title, sizeof(title));
        draw_clipped_text(14, y, cols, title, UI_CYAN, UI_CARD);
    }
    y += 14;
    draw_wrapped_text(14, y, cols,
                      s_launch_err[0] ? s_launch_err : "Unknown error",
                      UI_RED, UI_CARD, content_bottom() - 6);
    if (touch_available()) {
        draw_touch_bar(k_launch_btns, 1);
    } else {
        draw_footer("A/B: BACK TO ROM INFO");
    }
    present_screen();
}

static void draw_sd_error_screen(void)
{
    int w = (int)s_disp.width;
    draw_background();
    draw_header("SD CARD", NULL);

    int top = UI_LIST_TOP - 2;
    draw_card(6, top, w - 12, content_bottom() - top);
    int cols = (w - 28) / 6;
    if (cols < 8) {
        cols = 8;
    }
    int y = top + 8;
    char line[64];
    snprintf(line, sizeof(line), "MOUNT ERR 0x%x", (unsigned)s_sd_err);
    draw_clipped_text(14, y, cols, line, UI_RED, UI_CARD);
    y += 11;
    draw_clipped_text(14, y, cols, esp_err_to_name(s_sd_err),
                      UI_TEXT, UI_CARD);
    y += 13;
    st7735_fill_rect(&s_disp, 14, y, w - 28, 1, UI_BORDER);
    y += 6;
    draw_clipped_text(14, y, cols, "CHECK WIRING", UI_YELLOW, UI_CARD);
    y += 11;
    snprintf(line, sizeof(line), "MISO=%d  CS=%d", PIN_SPI_MISO, PIN_SD_CS);
    draw_clipped_text(14, y, cols, line, UI_TEXT, UI_CARD);
    y += 10;
    draw_clipped_text(14, y, cols, "3.3V + COMMON GND", UI_TEXT, UI_CARD);
    y += 10;
    draw_clipped_text(14, y, cols, "Reseat microSD card", UI_TEXT, UI_CARD);
    y += 14;
    if (y + 8 <= content_bottom() - 4) {
        draw_clipped_text(14, y, cols, "L: WiFi upload", UI_GREEN, UI_CARD);
    }
    if (touch_available()) {
        draw_touch_bar(k_sd_error_btns, 2);
    } else {
        draw_footer("A:RETRY  L:WIFI");
    }
    present_screen();
}

/* Draw a 25x25 Version-2 QR symbol with a 2-module white quiet zone.
 * module_px is in logical UI pixels (scaled by the display driver). */
static bool draw_qr_code(int x, int y, int module_px, const char *text)
{
    static uint8_t modules[QR_V2_MODULES][QR_V2_MODULES];
    if (!qr_encode_v2l(text, modules)) {
        return false;
    }
    const int quiet = 2;
    const int span = (QR_V2_MODULES + quiet * 2) * module_px;
    const uint16_t white = RGB565(255, 255, 255);
    const uint16_t black = RGB565(0, 0, 0);
    st7735_fill_rect(&s_disp, x, y, span, span, white);
    for (int my = 0; my < QR_V2_MODULES; my++) {
        for (int mx = 0; mx < QR_V2_MODULES; mx++) {
            if (modules[my][mx]) {
                st7735_fill_rect(&s_disp, x + (mx + quiet) * module_px,
                                 y + (my + quiet) * module_px,
                                 module_px, module_px, black);
            }
        }
    }
    return true;
}

static void draw_portal_screen(const wifi_portal_status_t *st)
{
    int w = (int)s_disp.width;
    draw_background();
    draw_header("WIFI UPLOAD", st->sta ? "STA" : "AP");

    bool uploading = st->uploading;
    bool compact = w < 200;
    int top = UI_LIST_TOP - 2;
    int bottom = uploading ? ((int)s_disp.height - 16) : content_bottom();
    draw_card(6, top, w - 12, bottom - top);
    int cols = (w - 28) / 6;
    if (cols < 8) {
        cols = 8;
    }

    char line[96];
    char url[40];
    snprintf(url, sizeof(url), "http://%s/", st->ip);

    if (uploading) {
        int y = top + 7;
        if (st->sta) {
            snprintf(line, sizeof(line), "WiFi: %.30s", st->ssid);
            draw_clipped_text(14, y, cols, line, UI_TEXT, UI_CARD);
            y += 10;
            draw_clipped_text(14, y, cols, "Joined local network",
                              UI_MUTED, UI_CARD);
        } else {
            snprintf(line, sizeof(line), "AP: %.30s", st->ssid);
            draw_clipped_text(14, y, cols, line, UI_TEXT, UI_CARD);
            y += 10;
            if (st->password[0]) {
                snprintf(line, sizeof(line), "PW: %.30s", st->password);
            } else {
                snprintf(line, sizeof(line), "PW: (open)");
            }
            draw_clipped_text(14, y, cols, line, UI_MUTED, UI_CARD);
        }
        y += 13;
        draw_clipped_text(14, y, cols, url, UI_CYAN, UI_CARD);
        y += 12;
        snprintf(line, sizeof(line), "Store: %s",
                 st->sd_present ? "microSD card" : "internal flash");
        draw_clipped_text(14, y, cols, line,
                          st->sd_present ? UI_GREEN : UI_YELLOW, UI_CARD);
        y += 14;

        char fname[64];
        size_t n = strlen(st->filename);
        if (n > (size_t)cols) {
            n = (size_t)cols;
        }
        memcpy(fname, st->filename, n);
        fname[n] = '\0';
        draw_clipped_text(14, y, cols, fname, UI_TEXT, UI_CARD);

        int bar_x = 14, bar_w = w - 28, bar_h = 10;
        int bar_y = y + 13;
        st7735_fill_rect(&s_disp, bar_x, bar_y, bar_w, bar_h, UI_TRACK);
        st7735_fill_rect(&s_disp, bar_x, bar_y, bar_w, 1, UI_BORDER);
        int pct = st->pct;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        int fill = (bar_w * pct) / 100;
        if (fill > 0) {
            st7735_fill_rect(&s_disp, bar_x, bar_y + 1, fill, bar_h - 1,
                             UI_GREEN);
        }
        char pbuf[32];
        snprintf(pbuf, sizeof(pbuf), "%d%%", pct);
        ui_draw_text(14, bar_y + 14, pbuf, UI_GREEN, UI_CARD, 1);
    } else {
        const char *msg = st->last_message[0] ? st->last_message
                                              : "Scan QR or open URL";
        uint16_t msg_color = st->last_ok ? UI_TEXT : UI_RED;
        if (compact) {
            const int module_px = 2;
            const int span = (QR_V2_MODULES + 4) * module_px;
            int qx = (w - span) / 2;
            int qy = top + 3;
            if (!draw_qr_code(qx, qy, module_px, url)) {
                draw_clipped_text(14, qy + 20, cols, "QR unavailable",
                                  UI_RED, UI_CARD);
            }
            int y = qy + span + 1;
            int ulen = (int)strlen(url);
            int ux = (w - ulen * 6) / 2;
            if (ux < 10) ux = 10;
            draw_clipped_text(ux, y, cols, url, UI_CYAN, UI_CARD);
            y += 9;
            snprintf(line, sizeof(line), "Store: %s",
                     st->sd_present ? "microSD" : "flash");
            draw_clipped_text(14, y, cols, line,
                              st->sd_present ? UI_GREEN : UI_YELLOW, UI_CARD);
            y += 9;
            draw_clipped_text(14, y, cols, msg, msg_color, UI_CARD);
        } else {
            const int module_px = 2;
            const int span = (QR_V2_MODULES + 4) * module_px;
            int qx = 14;
            int qy = top + 10;
            if (!draw_qr_code(qx, qy, module_px, url)) {
                draw_clipped_text(14, qy + 20, 16, "QR unavailable",
                                  UI_RED, UI_CARD);
            }
            int tx = qx + span + 6;
            int tcols = (w - tx - 12) / 6;
            if (tcols < 10) {
                tcols = 10;
            }
            int y = top + 6;
            if (st->sta) {
                snprintf(line, sizeof(line), "WiFi: %.30s", st->ssid);
                draw_clipped_text(tx, y, tcols, line, UI_TEXT, UI_CARD);
                y += 10;
                draw_clipped_text(tx, y, tcols, "Joined network",
                                  UI_MUTED, UI_CARD);
            } else {
                snprintf(line, sizeof(line), "AP: %.30s", st->ssid);
                draw_clipped_text(tx, y, tcols, line, UI_TEXT, UI_CARD);
                y += 10;
                if (st->password[0]) {
                    snprintf(line, sizeof(line), "PW: %.30s", st->password);
                } else {
                    snprintf(line, sizeof(line), "PW: (open)");
                }
                draw_clipped_text(tx, y, tcols, line, UI_MUTED, UI_CARD);
            }
            y += 13;
            draw_clipped_text(tx, y, tcols, url, UI_CYAN, UI_CARD);
            y += 12;
            snprintf(line, sizeof(line), "Store: %s",
                     st->sd_present ? "microSD card" : "internal flash");
            draw_clipped_text(tx, y, tcols, line,
                              st->sd_present ? UI_GREEN : UI_YELLOW,
                              UI_CARD);
            y += 13;
            draw_wrapped_text(tx, y, tcols, msg, msg_color, UI_CARD,
                              bottom - 4);
        }
    }

    if (uploading) {
        draw_footer("UPLOADING - PLEASE WAIT");
    } else if (touch_available()) {
        draw_touch_bar(k_portal_btns, 2);
    } else {
        draw_footer("B: EXIT  A: RESCAN");
    }
    present_screen();
}

static void draw_current_screen(void)
{
    switch (s_screen) {
    case SCREEN_MENU:     draw_menu_screen(); break;
    case SCREEN_DETAIL:   draw_detail_screen(); break;
    case SCREEN_LAUNCH:   draw_launch_screen(); break;
    case SCREEN_SD_ERROR: draw_sd_error_screen(); break;
    case SCREEN_PORTAL: {
        wifi_portal_status_t st;
        wifi_portal_get_status(&st);
        draw_portal_screen(&st);
        break;
    }
    default:              draw_menu_screen(); break;
    }
}

static void refresh_rom_list(void)
{
    s_sd_mounted = sd_card_is_mounted();
    if (s_sd_mounted) {
        if (rom_list_scan(s_roms) < 0) {
            s_roms->count = 0;
            s_roms->total_gba = 0;
        }
    } else {
        memset(s_roms, 0, sizeof(*s_roms));
    }

    char fname[128];
    uint32_t fsize = 0;
    if (rom_flashed_info(fname, sizeof(fname), &fsize)) {
        bool dup = false;
        for (int i = 0; i < s_roms->count; i++) {
            if (strcasecmp(s_roms->items[i].name, fname) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup && s_roms->count < MAX_ROMS) {
            rom_entry_t *e = &s_roms->items[s_roms->count++];
            snprintf(e->name, sizeof(e->name), "%s", fname);
            e->size = fsize;
            e->from_flash = 1;
            ESP_LOGI(TAG, "flash ROM available: %s (%lu bytes)", fname,
                     (unsigned long)fsize);
        }
    }
    if (s_roms->count == 0) {
        s_selected = 0;
        s_top = 0;
    } else {
        if (s_selected >= s_roms->count) {
            s_selected = s_roms->count - 1;
        }
        if (s_selected < 0) {
            s_selected = 0;
        }
        ensure_selected_visible();
    }
}

static bool mount_and_scan(void)
{
    ESP_LOGI(TAG, "SD: mounting %s ...", SD_MOUNT_POINT);
    s_sd_mounted = false;
    s_sd_err = sd_card_mount(&s_card);
    if (s_sd_err != ESP_OK) {
        ESP_LOGE(TAG, "SD: mount failed: %s (0x%x)",
                 esp_err_to_name(s_sd_err), s_sd_err);
    } else {
        s_sd_mounted = true;
        uint64_t total = 0, free_bytes = 0;
        if (sd_card_info(&total, &free_bytes) == ESP_OK) {
            ESP_LOGI(TAG, "SD: total %llu MB, free %llu MB",
                     (unsigned long long)(total / (1024 * 1024)),
                     (unsigned long long)(free_bytes / (1024 * 1024)));
        }
    }
    refresh_rom_list();
    return s_sd_mounted;
}

static void show_splash(void)
{
    int w = (int)s_disp.width;
    int h = (int)s_disp.height;
    draw_background();

    int card_h = h >= 150 ? 96 : 84;
    int card_y = (h - card_h) / 2;
    int card_x = 16;
    int card_w = w - 32;
    draw_card(card_x, card_y, card_w, card_h);
    st7735_fill_rect(&s_disp, card_x, card_y + 1, card_w, 1, UI_ACCENT);

    const char *t1 = "RETRO";
    const char *t2 = "STATION";
    int ty = card_y + 10;
    ui_draw_text( (w - (int)strlen(t1) * 12) / 2, ty, t1,
                     UI_TEXT, UI_CARD, 2);
    ui_draw_text( (w - (int)strlen(t2) * 12) / 2, ty + 18, t2,
                     UI_CYAN, UI_CARD, 2);
    st7735_fill_rect(&s_disp, w / 2 - 22, ty + 40, 44, 2, UI_ACCENT);
    const char *sub = "GBA HANDHELD";
    ui_draw_text( (w - (int)strlen(sub) * 6) / 2, ty + 48, sub,
                     UI_MUTED, UI_CARD, 1);
    const char *msg = "Mounting microSD...";
    ui_draw_text( (w - (int)strlen(msg) * 6) / 2, ty + 64, msg,
                     UI_CYAN, UI_CARD, 1);
    present_screen();
}

static void launch_selected_rom(void)
{
    if (s_roms->count <= 0) {
        return;
    }
    s_screen = SCREEN_LAUNCH;
    s_launch_err[0] = '\0';
    draw_progress_screen("Starting...", 0);
    char err[96] = {0};
    bool started = gba_runner_run(
        &s_disp, s_roms->items[s_selected].name,
        launch_progress_cb, NULL, err, sizeof(err));
    if (!started) {
        snprintf(s_launch_err, sizeof(s_launch_err), "%s",
                 err[0] ? err : "Launch failed");
        ESP_LOGE(TAG, "launch failed: %s", s_launch_err);
        draw_launch_screen();
    }
}

static bool portal_state_differs(const wifi_portal_status_t *a,
                                 const wifi_portal_status_t *b)
{
    return a->active != b->active ||
           a->sta != b->sta ||
           a->sd_present != b->sd_present ||
           a->uploading != b->uploading ||
           a->last_ok != b->last_ok ||
           a->pct != b->pct ||
           a->generation != b->generation ||
           strcmp(a->filename, b->filename) != 0 ||
           strcmp(a->last_message, b->last_message) != 0 ||
           strcmp(a->ssid, b->ssid) != 0 ||
           strcmp(a->password, b->password) != 0 ||
           strcmp(a->ip, b->ip) != 0;
}

static bool enter_portal(void)
{
    s_sd_mounted = sd_card_is_mounted();
    if (!wifi_portal_start(s_sd_mounted)) {
        ESP_LOGE(TAG, "WiFi portal start failed");
        return false;
    }
    s_screen = SCREEN_PORTAL;
    wifi_portal_get_status(&s_portal_cache);
    s_portal_cache_valid = true;
    s_portal_last_gen = s_portal_cache.generation;
    draw_portal_screen(&s_portal_cache);
    return true;
}

static void menu_rescan(void)
{
    if (sd_card_is_mounted()) {
        refresh_rom_list();
        s_screen = SCREEN_MENU;
    } else {
        mount_and_scan();
        if (s_roms->count > 0 || s_sd_mounted) {
            s_screen = SCREEN_MENU;
        } else {
            s_screen = SCREEN_SD_ERROR;
        }
    }
    draw_current_screen();
}

static void portal_exit(void)
{
    wifi_portal_status_t st;
    wifi_portal_get_status(&st);
    if (st.uploading) {
        return;
    }
    wifi_portal_stop();
    s_portal_cache_valid = false;
    refresh_rom_list();
    s_screen = SCREEN_MENU;
    draw_current_screen();
}

static void handle_touch(int x, int y)
{
    switch (s_screen) {
    case SCREEN_MENU: {
        int b = touch_bar_hit(x, y, 5);
        if (b == 0) {
            if (s_roms->count > 0) {
                s_selected = (s_selected + s_roms->count - 1) % s_roms->count;
                draw_menu_screen();
            }
            return;
        }
        if (b == 1) {
            if (s_roms->count > 0) {
                s_selected = (s_selected + 1) % s_roms->count;
                draw_menu_screen();
            }
            return;
        }
        if (b == 2) {
            if (s_roms->count > 0) {
                s_screen = SCREEN_DETAIL;
                draw_detail_screen();
            }
            return;
        }
        if (b == 3) {
            menu_rescan();
            return;
        }
        if (b == 4) {
            enter_portal();
            return;
        }
        if (s_roms->count > 0 && y >= UI_LIST_TOP && y < content_bottom()) {
            int row = (y - UI_LIST_TOP) / menu_row_height();
            int rows = visible_rows();
            int idx = s_top + row;
            if (row >= 0 && row < rows && idx < s_roms->count) {
                s_selected = idx;
                s_screen = SCREEN_DETAIL;
                draw_detail_screen();
            }
        }
        break;
    }
    case SCREEN_DETAIL: {
        int b = touch_bar_hit(x, y, 2);
        if (b == 0) {
            launch_selected_rom();
            return;
        }
        if (b == 1) {
            s_screen = SCREEN_MENU;
            draw_menu_screen();
            return;
        }
        if (s_roms->count > 0) {
            if (y >= (int)s_disp.height / 2) {
                launch_selected_rom();
            } else {
                s_screen = SCREEN_MENU;
                draw_menu_screen();
            }
        }
        break;
    }
    case SCREEN_LAUNCH:
        s_screen = SCREEN_DETAIL;
        draw_detail_screen();
        break;
    case SCREEN_SD_ERROR: {
        int b = touch_bar_hit(x, y, 2);
        if (b == 0) {
            mount_and_scan();
            if (s_roms->count > 0 || s_sd_mounted) {
                s_screen = SCREEN_MENU;
            } else {
                s_screen = SCREEN_SD_ERROR;
            }
            draw_current_screen();
        } else if (b == 1) {
            enter_portal();
        }
        break;
    }
    case SCREEN_PORTAL: {
        wifi_portal_status_t st;
        wifi_portal_get_status(&st);
        if (st.uploading) {
            break;
        }
        int b = touch_bar_hit(x, y, 2);
        if (b == 0) {
            portal_exit();
        } else if (b == 1) {
            refresh_rom_list();
            s_portal_cache_valid = false;
        }
        break;
    }
    default:
        break;
    }
}

static void validate_board_pins(void)
{
    struct {
        const char *name;
        int pin;
    } pins[] = {
        {"SPI_SCK", PIN_SPI_SCK}, {"SPI_MOSI", PIN_SPI_MOSI},
        {"SPI_MISO", PIN_SPI_MISO}, {"SD_CS", PIN_SD_CS},
        {"LCD_CS", PIN_LCD_CS}, {"LCD_DC", PIN_LCD_DC},
        {"LCD_RST", PIN_LCD_RST},
        {"BTN_UP", PIN_BTN_UP}, {"BTN_DOWN", PIN_BTN_DOWN},
        {"BTN_LEFT", PIN_BTN_LEFT}, {"BTN_RIGHT", PIN_BTN_RIGHT},
        {"BTN_A", PIN_BTN_A}, {"BTN_B", PIN_BTN_B},
        {"BTN_SELECT", PIN_BTN_SELECT}, {"BTN_START", PIN_BTN_START},
        {"BTN_L", PIN_BTN_L}, {"BTN_R", PIN_BTN_R},
        {"LCD_BL", PIN_LCD_BL},
#if BOARD_TOUCH_ENABLED
        {"TOUCH_CLK", PIN_TOUCH_CLK}, {"TOUCH_CS", PIN_TOUCH_CS},
        {"TOUCH_DIN", PIN_TOUCH_DIN}, {"TOUCH_DOUT", PIN_TOUCH_DOUT},
        {"TOUCH_IRQ", PIN_TOUCH_IRQ},
#endif
#if BOARD_AUDIO_DEV != BOARD_AUDIO_NONE
        {"AUDIO_BCLK", CONFIG_BOARD_AUDIO_I2S_BCLK},
        {"AUDIO_WS", CONFIG_BOARD_AUDIO_I2S_WS},
        {"AUDIO_DOUT", CONFIG_BOARD_AUDIO_I2S_DOUT},
        {"AUDIO_MCLK", CONFIG_BOARD_AUDIO_I2S_MCLK},
#if BOARD_AUDIO_DEV == BOARD_AUDIO_ES8311
        {"ES8311_SDA", CONFIG_BOARD_AUDIO_ES8311_SDA},
        {"ES8311_SCL", CONFIG_BOARD_AUDIO_ES8311_SCL},
        {"ES8311_PA", CONFIG_BOARD_AUDIO_ES8311_PA},
#endif
#endif
    };
    uint64_t used = 0;
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        int pin = pins[i].pin;
        if (pin < 0) {
            continue;
        }
        if (pin > 48) {
            ESP_LOGE(TAG, "board config: %s GPIO%d is out of range",
                     pins[i].name, pin);
            continue;
        }
        if (used & (1ULL << pin)) {
            ESP_LOGE(TAG, "board config: GPIO%d is assigned more than once (%s)",
                     pin, pins[i].name);
        }
        used |= (1ULL << pin);
        if (pin == 19 || pin == 20) {
            ESP_LOGW(TAG, "board config: GPIO%d is the USB D-/D+ pin", pin);
        } else if (pin >= 26 && pin <= 37) {
            ESP_LOGW(TAG, "board config: GPIO%d is used by SPI flash/octal PSRAM",
                     pin);
        } else if (pin == 0 || pin == 3 || pin == 45 || pin == 46) {
            ESP_LOGW(TAG, "board config: GPIO%d is a strapping pin", pin);
        }
    }
}

void app_main(void)
{
    s_roms = (rom_list_t *)heap_caps_calloc(1, sizeof(rom_list_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "==========================================");
    ESP_LOGI(TAG, " ESP32-S3 retro handheld - ROM browser");
    ESP_LOGI(TAG, " display=%s %sx%s ui_scale=%u",
             BOARD_LCD_DRIVER == BOARD_LCD_DRIVER_ST7796S ? "ST7796S" : "ST7735",
             BOARD_LCD_DRIVER == BOARD_LCD_DRIVER_ST7796S ? "480" : "160",
             BOARD_LCD_DRIVER == BOARD_LCD_DRIVER_ST7796S ? "320" : "128",
             (unsigned)BOARD_LCD_UI_SCALE);
    ESP_LOGI(TAG, "==========================================");
    validate_board_pins();

    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    if (nvs_err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(nvs_err));
    }

    /* Keep the microSD deselected before the shared SPI clock starts
     * toggling for the display, otherwise the card sees garbage commands
     * while its CS pin is still floating after reset. */
    {
        gpio_config_t sd_cs = {
            .pin_bit_mask = (1ULL << PIN_SD_CS),
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&sd_cs);
        gpio_set_level(PIN_SD_CS, 1);
    }

    // Shared SPI2/FSPI bus: display + microSD.
    spi_bus_config_t buscfg = {
        .mosi_io_num = PIN_SPI_MOSI,
        .miso_io_num = PIN_SPI_MISO,
        .sclk_io_num = PIN_SPI_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 32768,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    ESP_LOGI(TAG, "SPI bus ready: SCK=%d MOSI=%d MISO=%d",
             PIN_SPI_SCK, PIN_SPI_MOSI, PIN_SPI_MISO);

    ESP_LOGI(TAG, "initialising display CS=%d DC=%d RST=%d BL=%d",
             PIN_LCD_CS, PIN_LCD_DC, PIN_LCD_RST, PIN_LCD_BL);
    ESP_ERROR_CHECK(display_init(&s_disp, SPI2_HOST, BOARD_LCD_DRIVER,
                                 PIN_LCD_CS, PIN_LCD_DC, PIN_LCD_RST,
                                 PIN_LCD_BL, LCD_SPI_HZ, LCD_BGR, LCD_INVERT));
    st7735_set_rotation(&s_disp, LCD_ROTATION);

    buttons_init();
    ESP_LOGI(TAG, "buttons ready: UP=%d DOWN=%d LEFT=%d RIGHT=%d A=%d B=%d SEL=%d START=%d L=%d R=%d",
             PIN_BTN_UP, PIN_BTN_DOWN, PIN_BTN_LEFT, PIN_BTN_RIGHT,
             PIN_BTN_A, PIN_BTN_B, PIN_BTN_SELECT, PIN_BTN_START,
             PIN_BTN_L, PIN_BTN_R);
    touch_init();

    show_splash();

    bool mounted = mount_and_scan();
    if (mounted || s_roms->count > 0) {
        s_screen = SCREEN_MENU;
        draw_current_screen();
    } else if (enter_portal()) {
        ESP_LOGI(TAG, "no SD and no flashed ROM: WiFi uploader started");
    } else {
        s_screen = SCREEN_SD_ERROR;
        draw_current_screen();
    }

    TickType_t last_anim = xTaskGetTickCount();
    while (1) {
        bool interacted = false;
        if (s_screen == SCREEN_PORTAL) {
            wifi_portal_status_t st;
            wifi_portal_get_status(&st);
            if (st.generation != s_portal_last_gen) {
                s_portal_last_gen = st.generation;
                refresh_rom_list();
            }
            if (!s_portal_cache_valid || portal_state_differs(&st, &s_portal_cache)) {
                s_portal_cache = st;
                s_portal_cache_valid = true;
                draw_portal_screen(&st);
            }
        }

        if (touch_available()) {
            int tx = 0, ty = 0;
            bool touched = touch_poll(&tx, &ty, s_disp.width, s_disp.height);
            if (touched && !s_touch_down) {
                s_touch_down = true;
                interacted = true;
                handle_touch(tx, ty);
            } else if (!touched) {
                s_touch_down = false;
            }
        }

        button_id_t ev = buttons_scan();
        if (ev != BTN_COUNT) {
            ESP_LOGI(TAG, "button: %s", button_name(ev));
            interacted = true;

            switch (s_screen) {
            case SCREEN_MENU:
                if (s_roms->count > 0) {
                    if (ev == BTN_UP) {
                        s_selected = (s_selected + s_roms->count - 1) % s_roms->count;
                        draw_menu_screen();
                    } else if (ev == BTN_DOWN) {
                        s_selected = (s_selected + 1) % s_roms->count;
                        draw_menu_screen();
                    } else if (ev == BTN_A || ev == BTN_START) {
                        s_screen = SCREEN_DETAIL;
                        draw_detail_screen();
                    }
                }
                if (ev == BTN_L) {
                    enter_portal();
                } else if (ev == BTN_SELECT || ev == BTN_B) {
                    if (sd_card_is_mounted()) {
                        refresh_rom_list();
                        s_screen = SCREEN_MENU;
                    } else {
                        mount_and_scan();
                        if (s_roms->count > 0 || s_sd_mounted) {
                            s_screen = SCREEN_MENU;
                        } else {
                            s_screen = SCREEN_SD_ERROR;
                        }
                    }
                    draw_current_screen();
                }
                break;

            case SCREEN_DETAIL:
                if (ev == BTN_B) {
                    s_screen = SCREEN_MENU;
                    draw_menu_screen();
                } else if (ev == BTN_A || ev == BTN_START) {
                    launch_selected_rom();
                }
                break;

            case SCREEN_LAUNCH:
                if (ev == BTN_A || ev == BTN_B || ev == BTN_START) {
                    s_screen = SCREEN_DETAIL;
                    draw_detail_screen();
                }
                break;

            case SCREEN_SD_ERROR:
                if (ev == BTN_A || ev == BTN_START) {
                    mount_and_scan();
                    if (s_roms->count > 0 || s_sd_mounted) {
                        s_screen = SCREEN_MENU;
                    } else {
                        s_screen = SCREEN_SD_ERROR;
                    }
                    draw_current_screen();
                } else if (ev == BTN_L) {
                    enter_portal();
                }
                break;

            case SCREEN_PORTAL: {
                wifi_portal_status_t st;
                wifi_portal_get_status(&st);
                if (st.uploading) {
                    break;
                }
                if (ev == BTN_B || ev == BTN_SELECT) {
                    wifi_portal_stop();
                    s_portal_cache_valid = false;
                    refresh_rom_list();
                    s_screen = SCREEN_MENU;
                    draw_current_screen();
                } else if (ev == BTN_A || ev == BTN_START) {
                    refresh_rom_list();
                    s_portal_cache_valid = false;
                }
                break;
            }

            default:
                break;
            }
        }
        if (interacted) {
            last_anim = xTaskGetTickCount();
        } else if ((s_screen == SCREEN_MENU || s_screen == SCREEN_DETAIL ||
                    s_screen == SCREEN_SD_ERROR) &&
                   (xTaskGetTickCount() - last_anim) >=
                       pdMS_TO_TICKS(ANIM_INTERVAL_MS)) {
            last_anim = xTaskGetTickCount();
            s_anim_phase++;
            int by0, by1;
            anim_band(&by0, &by1);
            st7735_set_clip_rows(&s_disp, by0, by1);
            s_anim_partial = true;
            draw_current_screen();
            s_anim_partial = false;
            st7735_clear_clip(&s_disp);
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}
