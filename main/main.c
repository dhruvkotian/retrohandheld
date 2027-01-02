#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "audio.h"
#include "board_pins.h"
#include "buttons.h"
#include "core_package.h"
#include "core_runtime.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "gba_runner.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "qr.h"
#include "rom_pack.h"
#include "screenshots.h"
#include "sd_card.h"
#include "st7735.h"
#include "touch.h"
#include "wifi_portal.h"

static const char *TAG = "retro";

#define SETTINGS_NVS_NS "espgba"
#define SETTINGS_NVS_BRIGHT "bright"
#define BRIGHTNESS_MIN 10
#define BRIGHTNESS_MAX 100
#define BRIGHTNESS_STEP 5

static st7735_t s_disp;
static rom_list_t *s_roms;
static screenshot_list_t *s_gallery;
static core_list_t *s_cores;
static rom_list_t s_roms_fallback;
static screenshot_list_t s_gallery_fallback;
static sdmmc_card_t *s_card;
static esp_err_t s_sd_err = ESP_FAIL;
static bool s_sd_mounted;

typedef enum {
    SCREEN_HOME = 0,
    SCREEN_LIBRARY,
    SCREEN_DETAIL,
    SCREEN_LAUNCH,
    SCREEN_SD_ERROR,
    SCREEN_PORTAL,
    SCREEN_SETTINGS,
    SCREEN_WIFI,
    SCREEN_GALLERY,
    SCREEN_GALLERY_VIEW,
    SCREEN_CORES,
    SCREEN_CORE_DETAIL,
} screen_t;

static screen_t s_screen = SCREEN_HOME;
static screen_t s_portal_back = SCREEN_HOME;
static int s_home_sel = 0;
static int s_settings_sel = 0;
static int s_selected = 0;
static int s_top = 0;
static int s_gallery_sel = 0;
static int s_gallery_top = 0;
static int s_core_sel = 0;
static int s_core_top = 0;
static core_entry_t s_core_view;
static char s_core_msg[96];
static int s_brightness = BRIGHTNESS_MAX;
static uint16_t *s_gallery_pixels;
static int s_gallery_img_w;
static int s_gallery_img_h;
static bool s_gallery_img_ok;
static char s_gallery_img_err[64];
static char s_launch_err[96];
static bool s_touch_down;

typedef enum {
    WIFI_VIEW_LIST = 0,
    WIFI_VIEW_SSID,
    WIFI_VIEW_PASS,
} wifi_view_t;

static wifi_view_t s_wifi_view = WIFI_VIEW_LIST;
static wifi_scan_list_t s_wifi_scan;
static int s_wifi_sel = 0;
static int s_wifi_top = 0;
static char s_wifi_msg[64];
static char s_wifi_edit_ssid[33];
static char s_wifi_edit_pass[65];
static int s_wifi_kbd_row = 0;
static int s_wifi_kbd_col = 0;
static int s_wifi_kbd_page = 0;
static bool s_wifi_kbd_shift = false;

#define WIFI_KBD_ROWS 4
#define WIFI_KBD_COLS 10
static const char k_wifi_kbd_letters[WIFI_KBD_ROWS][WIFI_KBD_COLS + 1] = {
    "qwertyuiop",
    "asdfghjkl,",
    "zxcvbnm.-_",
    "1234567890",
};
static const char k_wifi_kbd_symbols[WIFI_KBD_ROWS][WIFI_KBD_COLS + 1] = {
    "!@#$%^&*()",
    "-_=+[]{};:",
    "'\"/\\|~<>?@",
    "1234567890",
};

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

static const touch_btn_t k_home_btns[] = {
    {"UP", "UP", false}, {"DOWN", "DN", false}, {"OPEN", "A", true},
};
static const touch_btn_t k_menu_btns[] = {
    {"UP", "UP", false}, {"DOWN", "DN", false}, {"OPEN", "A", true},
    {"BACK", "B", false}, {"SCAN", "SC", false}, {"WIFI", "L", false},
};
static const touch_btn_t k_detail_btns[] = {
    {"PLAY", "A", true}, {"BACK", "B", false},
};
static const touch_btn_t k_launch_btns[] = {
    {"BACK", "B", false},
};
static const touch_btn_t k_settings_btns[] = {
    {"UP", "UP", false}, {"DOWN", "DN", false}, {"-", "-", false},
    {"+", "+", false}, {"BACK", "B", false},
};
static const touch_btn_t k_gallery_btns[] = {
    {"UP", "UP", false}, {"DOWN", "DN", false}, {"VIEW", "A", true},
    {"BACK", "B", false}, {"SCAN", "SC", false},
};
static const touch_btn_t k_gallery_view_btns[] = {
    {"PREV", "PRV", false}, {"BACK", "B", true}, {"NEXT", "NXT", false},
};
static const touch_btn_t k_sd_error_btns[] = {
    {"RETRY", "A", true}, {"WIFI", "L", false}, {"HOME", "B", false},
};
static const touch_btn_t k_portal_btns[] = {
    {"EXIT", "B", true}, {"RESCAN", "A", false},
};
static const touch_btn_t k_core_btns[] = {
    {"UP", "UP", false}, {"DOWN", "DN", false}, {"OPEN", "OP", true},
    {"DELETE", "DEL", false}, {"SYNC", "SY", false}, {"BACK", "BK", false},
};
static const touch_btn_t k_wifi_btns[] = {
    {"SCAN", "SCAN", true}, {"MANUAL", "MAN", false},
    {"FORGET", "CLR", false}, {"BACK", "BK", false},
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

static int clamp_brightness(int percent)
{
    if (percent < BRIGHTNESS_MIN) {
        return BRIGHTNESS_MIN;
    }
    if (percent > BRIGHTNESS_MAX) {
        return BRIGHTNESS_MAX;
    }
    return percent;
}

static void load_brightness(void)
{
    nvs_handle_t h;
    if (nvs_open(SETTINGS_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v = (uint8_t)BRIGHTNESS_MAX;
    if (nvs_get_u8(h, SETTINGS_NVS_BRIGHT, &v) == ESP_OK && v >= 10 && v <= 100) {
        s_brightness = clamp_brightness((int)v);
    }
    nvs_close(h);
}

static void store_brightness(void)
{
    nvs_handle_t h;
    if (nvs_open(SETTINGS_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, SETTINGS_NVS_BRIGHT, (uint8_t)s_brightness);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void brightness_set(int percent)
{
    int v = clamp_brightness(percent);
    if (v == s_brightness) {
        return;
    }
    s_brightness = v;
    st7735_set_backlight(&s_disp, s_brightness);
    store_brightness();
    ESP_LOGI(TAG, "brightness %d%%", s_brightness);
}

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
    int rows = (content_bottom() - UI_LIST_TOP) / menu_row_height();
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
    const char *dot = strrchr(file, '.');
    if (dot != NULL &&
        (strcasecmp(dot, ".gba") == 0 || strcasecmp(dot, ".gb") == 0 ||
         strcasecmp(dot, ".gbc") == 0 || strcasecmp(dot, ".nes") == 0 ||
         strcasecmp(dot, ".sms") == 0 || strcasecmp(dot, ".gg") == 0 ||
         strcasecmp(dot, ".sg") == 0 || strcasecmp(dot, ".a26") == 0 ||
         strcasecmp(dot, ".bin") == 0)) {
        n = (size_t)(dot - file);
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

/* ---- Main menu / settings / gallery ------------------------------------ */

#define HOME_ITEM_COUNT 4
#define HOME_ITEM_GAP 2
static const char *const k_home_titles[HOME_ITEM_COUNT] = {
    "GAME LIBRARY", "CORE MANAGER", "SETTINGS", "GALLERY",
};
static const char *const k_home_subtitles[HOME_ITEM_COUNT] = {
    "Play GBA/GB", "Cores & catalog", "Volume, WiFi, light", "Screenshots",
};

static uint16_t home_accent(int idx)
{
    switch (idx) {
    case 0: return UI_ACCENT;
    case 1: return UI_CYAN;
    case 2: return UI_YELLOW;
    default: return UI_GREEN;
    }
}

static void home_layout(int *card_y, int *item_h)
{
    int top = UI_LIST_TOP - 2;
    int card_h = content_bottom() - top;
    int h = (card_h - 5 - HOME_ITEM_GAP * (HOME_ITEM_COUNT - 1)) /
            HOME_ITEM_COUNT;
    if (h < 12) {
        h = 12;
    }
    *card_y = top;
    *item_h = h;
}

static int home_item_at(int y)
{
    int card_y = 0, item_h = 0;
    home_layout(&card_y, &item_h);
    int start = card_y + 2;
    for (int i = 0; i < HOME_ITEM_COUNT; i++) {
        int y0 = start + i * (item_h + HOME_ITEM_GAP);
        if (y >= y0 && y < y0 + item_h) {
            return i;
        }
    }
    return -1;
}

static void draw_home_screen(void)
{
    int w = (int)s_disp.width;
    draw_background();
    draw_header("MAIN MENU", NULL);

    int card_y = 0, item_h = 0;
    home_layout(&card_y, &item_h);
    draw_card(6, card_y, w - 12, content_bottom() - card_y);

    int start_y = card_y + 2;
    int title_scale = (w >= 200) ? 2 : 1;
    int title_h = 8 * title_scale;
    for (int i = 0; i < HOME_ITEM_COUNT; i++) {
        int y = start_y + i * (item_h + HOME_ITEM_GAP);
        int x = 9;
        int iw = w - 18;
        int rh = item_h;
        bool hi = (i == s_home_sel);
        if (hi) {
            st7735_blend_rect(&s_disp, x, y, iw, rh, UI_SELECT, 225);
            st7735_fill_rect(&s_disp, x, y, 3, rh, UI_CYAN);
            st7735_fill_rect(&s_disp, x + 3, y, iw - 3, 1,
                             UI_SELECT_EDGE);
        } else {
            st7735_blend_rect(&s_disp, x, y, iw, rh, RGB565(22, 38, 72),
                              90);
        }
        uint16_t accent = home_accent(i);
        int icon_sz = (rh >= 20) ? 14 : 12;
        int ix = x + 7;
        int iy = y + (rh - icon_sz) / 2;
        st7735_fill_rect(&s_disp, ix, iy, icon_sz, icon_sz, accent);
        st7735_fill_rect(&s_disp, ix + 3, iy + 3, icon_sz - 6, icon_sz - 6,
                         hi ? UI_SELECT : RGB565(13, 21, 43));
        st7735_fill_rect(&s_disp, ix + icon_sz / 2 - 2,
                         iy + icon_sz / 2 - 2, 4, 4,
                         hi ? UI_CYAN : accent);

        int tx = x + 25;
        int content_h = title_h + 2 + 8;
        int ty = y + (rh - content_h) / 2;
        if (ty < y) {
            ty = y;
        }
        ui_draw_text(tx, ty, k_home_titles[i], UI_TEXT,
                     hi ? UI_SELECT : UI_CARD, title_scale);
        int sub_cols = (x + iw - 6 - tx) / 6;
        if (sub_cols < 4) {
            sub_cols = 4;
        }
        draw_clipped_text(tx, ty + title_h + 2, sub_cols,
                          k_home_subtitles[i],
                          hi ? UI_TEXT : UI_MUTED,
                          hi ? UI_SELECT : UI_CARD);
    }

    if (touch_available()) {
        draw_touch_bar(k_home_btns, 3);
    } else {
        draw_footer("UP/DN A:OPEN");
    }
    present_screen();
}

#define SETTINGS_ROW_COUNT 4
#define SETTINGS_ROW_AUDIO 0
#define SETTINGS_ROW_VOLUME 1
#define SETTINGS_ROW_BRIGHTNESS 2
#define SETTINGS_ROW_WIFI 3

typedef struct {
    int card_y;
    int row_h;
    int gap;
    int pad;
} settings_geom_t;

static void settings_layout(settings_geom_t *g)
{
    int top = UI_LIST_TOP - 2;
    int avail = content_bottom() - top;
    int pad = avail >= 100 ? 4 : 3;
    int gap = avail >= 100 ? 3 : 2;
    int rh = (avail - 2 * pad - (SETTINGS_ROW_COUNT - 1) * gap) /
             SETTINGS_ROW_COUNT;
    if (rh < 18) {
        rh = 18;
    }
    g->card_y = top;
    g->row_h = rh;
    g->gap = gap;
    g->pad = pad;
}

static int settings_row_y(const settings_geom_t *g, int i)
{
    return g->card_y + g->pad + i * (g->row_h + g->gap);
}

static int settings_row_at(int y)
{
    settings_geom_t g;
    settings_layout(&g);
    for (int i = 0; i < SETTINGS_ROW_COUNT; i++) {
        int y0 = settings_row_y(&g, i);
        if (y >= y0 && y < y0 + g.row_h) {
            return i;
        }
    }
    return -1;
}

static void draw_settings_screen(void)
{
    static const char *const labels[SETTINGS_ROW_COUNT] = {
        "AUDIO", "VOLUME", "BRIGHTNESS", "WIFI",
    };
    int w = (int)s_disp.width;
    draw_background();
    draw_header("SETTINGS", NULL);

    settings_geom_t g;
    settings_layout(&g);
    draw_card(6, g.card_y, w - 12, content_bottom() - g.card_y);

    bool audio_hw = audio_hardware_available();
    bool audio_on = audio_is_enabled();

    for (int i = 0; i < SETTINGS_ROW_COUNT; i++) {
        int y = settings_row_y(&g, i);
        int x = 9;
        int iw = w - 18;
        bool hi = (i == s_settings_sel);
        if (hi) {
            st7735_blend_rect(&s_disp, x, y, iw, g.row_h, UI_SELECT, 225);
            st7735_fill_rect(&s_disp, x, y, 3, g.row_h, UI_CYAN);
            st7735_fill_rect(&s_disp, x + 3, y, iw - 3, 1,
                             UI_SELECT_EDGE);
        } else {
            st7735_blend_rect(&s_disp, x, y, iw, g.row_h,
                              RGB565(22, 38, 72), 70);
        }

        int cy = y + 2;
        if (i == SETTINGS_ROW_WIFI) {
            ui_draw_text(15, cy, labels[i], UI_TEXT,
                         hi ? UI_SELECT : UI_CARD, 1);
            char ssid[33] = "";
            bool configured = wifi_portal_get_saved(ssid, sizeof(ssid),
                                                    NULL);
            int maxc = (w - 15 - (15 + 36)) / 6;
            if (maxc < 4) {
                maxc = 4;
            }
            char shown[40];
            if (configured) {
                snprintf(shown, sizeof(shown), "%s", ssid);
            } else {
                snprintf(shown, sizeof(shown), "NOT SET");
            }
            int len = (int)strlen(shown);
            char val[40];
            if (len > maxc) {
                memcpy(val, shown, (size_t)maxc);
                val[maxc] = '\0';
            } else {
                snprintf(val, sizeof(val), "%s", shown);
            }
            int vlen = (int)strlen(val);
            ui_draw_text(w - 15 - vlen * 6, cy, val,
                         configured ? UI_GREEN : UI_MUTED,
                         hi ? UI_SELECT : UI_CARD, 1);
            int hint_y = y + (g.row_h >= 22 ? 12 : 11);
            int hint_cols = (w - 30) / 6;
            draw_clipped_text(15, hint_y, hint_cols,
                              configured ? "Tap to change or forget"
                                         : "Tap to scan or enter name",
                              UI_MUTED, hi ? UI_SELECT : UI_CARD);
            continue;
        }

        bool row_enabled = true;
        int percent = 0;
        uint16_t fill_color = UI_CYAN;
        char val[16];
        bool audio_row = (i == SETTINGS_ROW_AUDIO);
        if (audio_row) {
            row_enabled = audio_hw;
            percent = audio_on ? 100 : 0;
            fill_color = UI_GREEN;
            if (!audio_hw) {
                snprintf(val, sizeof(val), "N/A");
            } else {
                snprintf(val, sizeof(val), "%s", audio_on ? "ON" : "OFF");
            }
        } else if (i == SETTINGS_ROW_VOLUME) {
            row_enabled = audio_hw && audio_on;
            percent = audio_get_volume();
            fill_color = UI_CYAN;
            if (row_enabled) {
                snprintf(val, sizeof(val), "%d%%", percent);
            } else {
                snprintf(val, sizeof(val), "N/A");
            }
        } else {
            row_enabled = s_disp.bl >= 0;
            percent = s_brightness;
            fill_color = UI_YELLOW;
            if (row_enabled) {
                snprintf(val, sizeof(val), "%d%%", percent);
            } else {
                snprintf(val, sizeof(val), "N/A");
            }
        }

        ui_draw_text(15, cy, labels[i],
                     row_enabled ? UI_TEXT : UI_MUTED,
                     hi ? UI_SELECT : UI_CARD, 1);
        int vlen = (int)strlen(val);
        uint16_t vcol = UI_MUTED;
        if (row_enabled) {
            if (audio_row) {
                vcol = audio_on ? UI_GREEN : UI_MUTED;
            } else {
                vcol = fill_color;
            }
        }
        ui_draw_text(w - 15 - vlen * 6, cy, val, vcol,
                     hi ? UI_SELECT : UI_CARD, 1);

        int bx = 15;
        int bw = w - 30;
        int bh = 8;
        int by = y + g.row_h - bh - 2;
        st7735_fill_rect(&s_disp, bx, by, bw, bh, UI_TRACK);
        st7735_fill_rect(&s_disp, bx, by, bw, 1, UI_BORDER);
        if (row_enabled && percent > 0) {
            int fill = (bw * percent) / 100;
            if (fill < 1) {
                fill = 1;
            }
            st7735_fill_rect(&s_disp, bx, by + 1, fill, bh - 1,
                             fill_color);
        }
    }

    if (touch_available()) {
        draw_touch_bar(k_settings_btns, 5);
    } else {
        draw_footer("UP/DN L/R ADJ A:OPEN B:BACK");
    }
    present_screen();
}

/* ---- Settings: WiFi setup ---------------------------------------------- */

static void wifi_kbd_geom(int *x0, int *y0, int *kw, int *kh, int *gapx,
                          int *gapy)
{
    int w = (int)s_disp.width;
    int gx = 4;
    int gpx = 1;
    int key_w = (w - gx * 2 - (WIFI_KBD_COLS - 1) * gpx) / WIFI_KBD_COLS;
    int top = 37;
    int bottom = content_bottom() - 12;
    int gpy = w < 200 ? 1 : 2;
    int key_h = (bottom - top - (WIFI_KBD_ROWS - 1) * gpy) / WIFI_KBD_ROWS;
    if (key_h > 16) {
        key_h = 16;
    }
    if (key_h < 10) {
        key_h = 10;
    }
    if (key_w < 8) {
        key_w = 8;
    }
    *x0 = gx;
    *y0 = top;
    *kw = key_w;
    *kh = key_h;
    *gapx = gpx;
    *gapy = gpy;
}

static bool wifi_kbd_key_at(int x, int y, int *row_out, int *col_out)
{
    int x0, y0, kw, kh, gx, gy;
    wifi_kbd_geom(&x0, &y0, &kw, &kh, &gx, &gy);
    if (x < x0 || y < y0) {
        return false;
    }
    if ((x - x0) % (kw + gx) >= kw) {
        return false;
    }
    if ((y - y0) % (kh + gy) >= kh) {
        return false;
    }
    int col = (x - x0) / (kw + gx);
    int row = (y - y0) / (kh + gy);
    if (row < 0 || row >= WIFI_KBD_ROWS || col < 0 || col >= WIFI_KBD_COLS) {
        return false;
    }
    if (row_out != NULL) {
        *row_out = row;
    }
    if (col_out != NULL) {
        *col_out = col;
    }
    return true;
}

static void draw_wifi_keyboard(void)
{
    int w = (int)s_disp.width;
    bool ssid_view = s_wifi_view == WIFI_VIEW_SSID;
    draw_background();
    draw_header(ssid_view ? "NETWORK NAME" : "PASSWORD", NULL);

    st7735_fill_rect(&s_disp, 6, 20, w - 12, 15, RGB565(10, 16, 32));
    st7735_fill_rect(&s_disp, 6, 20, w - 12, 1, UI_CYAN);
    st7735_fill_rect(&s_disp, 6, 34, w - 12, 1, UI_CYAN);

    const char *src = ssid_view ? s_wifi_edit_ssid : s_wifi_edit_pass;
    int slen = (int)strlen(src);
    char shown[66];
    for (int i = 0; i < slen; i++) {
        shown[i] = ssid_view ? src[i] : '*';
    }
    shown[slen] = '\0';
    int maxc = (w - 18) / 6;
    if (maxc < 4) {
        maxc = 4;
    }
    int start = slen > maxc - 1 ? slen - (maxc - 1) : 0;
    char view[80];
    int o = 0;
    for (int i = start; i < slen && o < (int)sizeof(view) - 2; i++) {
        view[o++] = shown[i];
    }
    view[o++] = '_';
    view[o] = '\0';
    ui_draw_text(9, 23, view, UI_TEXT, RGB565(10, 16, 32), 1);

    const char (*layout)[WIFI_KBD_COLS + 1] =
        s_wifi_kbd_page == 0 ? k_wifi_kbd_letters : k_wifi_kbd_symbols;
    int x0, y0, kw, kh, gx, gy;
    wifi_kbd_geom(&x0, &y0, &kw, &kh, &gx, &gy);
    bool show_cursor = !touch_available();
    for (int r = 0; r < WIFI_KBD_ROWS; r++) {
        for (int c = 0; c < WIFI_KBD_COLS; c++) {
            char ch = layout[r][c];
            if (ch == '\0') {
                continue;
            }
            char lbl[2] = {ch, '\0'};
            if (s_wifi_kbd_page == 0 && s_wifi_kbd_shift && ch >= 'a' &&
                ch <= 'z') {
                lbl[0] = (char)(ch - 'a' + 'A');
            }
            int kx = x0 + c * (kw + gx);
            int ky = y0 + r * (kh + gy);
            bool hi = show_cursor && r == s_wifi_kbd_row &&
                      c == s_wifi_kbd_col;
            uint16_t fill = hi ? RGB565(38, 108, 214) : UI_BTN;
            uint16_t edge = hi ? UI_SELECT_EDGE : UI_BTN_EDGE;
            st7735_fill_rect(&s_disp, kx, ky, kw, kh, fill);
            st7735_fill_rect(&s_disp, kx, ky, kw, 1, edge);
            st7735_fill_rect(&s_disp, kx, ky + kh - 1, kw, 1, UI_TRACK);
            ui_draw_text(kx + (kw - 6) / 2, ky + (kh - 8) / 2, lbl, UI_TEXT,
                         fill, 1);
        }
    }

    if (s_wifi_msg[0] != '\0') {
        int mcols = (w - 12) / 6;
        draw_clipped_text(6, content_bottom() - 10, mcols, s_wifi_msg,
                          UI_YELLOW, UI_BG_BOT);
    }

    if (touch_available()) {
        touch_btn_t btns[6] = {
            {"SHIFT", "SH", s_wifi_kbd_shift},
            {s_wifi_kbd_page == 0 ? "123" : "ABC",
             s_wifi_kbd_page == 0 ? "123" : "ABC", false},
            {"DEL", "DL", false},
            {"SPACE", "SP", false},
            {"OK", "OK", true},
            {"BACK", "BK", false},
        };
        draw_touch_bar(btns, 6);
    } else {
        draw_footer("A:TYPE L:DEL B:BACK");
    }
    present_screen();
}

static void draw_wifi_screen(void)
{
    int w = (int)s_disp.width;
    draw_background();
    if (s_wifi_view != WIFI_VIEW_LIST) {
        draw_wifi_keyboard();
        return;
    }
    draw_header("WIFI", NULL);
    int card_y = 20;
    int card_bottom = content_bottom();
    draw_card(6, card_y, w - 12, card_bottom - card_y);

    int cols = (w - 24) / 6;
    if (cols < 8) {
        cols = 8;
    }
    char saved[33] = "";
    bool configured = wifi_portal_get_saved(saved, sizeof(saved), NULL);
    char line[64];
    if (configured) {
        snprintf(line, sizeof(line), "Network: %.32s", saved);
    } else {
        snprintf(line, sizeof(line), "No WiFi network saved");
    }
    int y = card_y + 4;
    draw_clipped_text(12, y, cols, line, configured ? UI_GREEN : UI_MUTED,
                      UI_CARD);
    y += 10;
    if (s_wifi_msg[0] != '\0') {
        draw_clipped_text(12, y, cols, s_wifi_msg, UI_YELLOW, UI_CARD);
    } else {
        draw_clipped_text(12, y, cols, "Tap SCAN or MANUAL", UI_MUTED,
                          UI_CARD);
    }
    y += 10;
    st7735_fill_rect(&s_disp, 10, y, w - 20, 1, UI_BORDER);
    y += 2;
    int list_top = y;

    int row_h = w < 200 ? 14 : 15;
    int rows = (card_bottom - list_top) / row_h;
    if (rows < 1) {
        rows = 1;
    }
    int count = s_wifi_scan.count;
    if (count <= 0) {
        draw_clipped_text(12, list_top + 3, cols, "No scan results yet",
                          UI_MUTED, UI_CARD);
    } else {
        if (s_wifi_sel < 0) {
            s_wifi_sel = 0;
        }
        if (s_wifi_sel >= count) {
            s_wifi_sel = count - 1;
        }
        if (s_wifi_sel < s_wifi_top) {
            s_wifi_top = s_wifi_sel;
        }
        if (s_wifi_sel >= s_wifi_top + rows) {
            s_wifi_top = s_wifi_sel - rows + 1;
        }
        if (s_wifi_top < 0) {
            s_wifi_top = 0;
        }
        int label_cols = (w - 12 - 24 - 12) / 6;
        if (label_cols < 6) {
            label_cols = 6;
        }
        for (int row = 0; row < rows; row++) {
            int idx = s_wifi_top + row;
            if (idx >= count) {
                break;
            }
            int ry = list_top + row * row_h;
            bool hi = idx == s_wifi_sel;
            if (hi) {
                st7735_blend_rect(&s_disp, 10, ry, w - 20, row_h,
                                  UI_SELECT, 210);
                st7735_fill_rect(&s_disp, 10, ry, 2, row_h, UI_CYAN);
            }
            const wifi_scan_ap_t *ap = &s_wifi_scan.items[idx];
            bool is_saved = configured && strcmp(saved, ap->ssid) == 0;
            draw_clipped_text(15, ry + 2, label_cols, ap->ssid,
                              hi ? UI_TEXT : (is_saved ? UI_CYAN : UI_TEXT),
                              UI_CARD);
            const char *tag = ap->authmode == 0 ? "OPEN" : "LOCK";
            draw_clipped_text(w - 12 - 24, ry + 2, 4, tag,
                              ap->authmode == 0 ? UI_GREEN : UI_YELLOW,
                              UI_CARD);
        }
    }

    if (touch_available()) {
        draw_touch_bar(k_wifi_btns, 4);
    } else {
        draw_footer("A:SCAN L:MAN B:BACK");
    }
    present_screen();
}

static void draw_gallery_screen(void)
{
    int w = (int)s_disp.width;
    draw_background();

    int count = s_gallery != NULL ? s_gallery->count : 0;
    char counter[24] = "";
    if (count > 0) {
        snprintf(counter, sizeof(counter), "%d/%d", s_gallery_sel + 1,
                 count);
    }
    draw_header("GALLERY", counter);

    int card_y = UI_LIST_TOP - 2;
    int card_h = content_bottom() - card_y;
    draw_card(6, card_y, w - 12, card_h);
    int cols = (w - 28) / 6;
    if (cols < 8) {
        cols = 8;
    }

    if (!sd_card_is_mounted()) {
        int y = card_y + 10;
        draw_clipped_text(14, y, cols, "SD CARD NOT MOUNTED", UI_RED,
                          UI_CARD);
        y += 16;
        draw_clipped_text(14, y, cols, "Insert card, then SCAN",
                          UI_TEXT, UI_CARD);
        y += 12;
        draw_clipped_text(14, y, cols, "Screenshots folder:", UI_MUTED,
                          UI_CARD);
        y += 11;
        draw_clipped_text(14, y, cols, "/screenshots/", UI_CYAN, UI_CARD);
    } else if (count == 0) {
        int y = card_y + 10;
        draw_clipped_text(14, y, cols, "NO SCREENSHOTS YET", UI_YELLOW,
                          UI_CARD);
        y += 16;
        draw_clipped_text(14, y, cols, "In game: L+R menu", UI_MUTED,
                          UI_CARD);
        y += 11;
        draw_clipped_text(14, y, cols, "Choose Screenshot", UI_GREEN,
                          UI_CARD);
        y += 14;
        draw_clipped_text(14, y, cols, "Saved to /screenshots/", UI_MUTED,
                          UI_CARD);
    } else {
        int rows = visible_rows();
        int row_h = menu_row_height();
        if (s_gallery_sel < s_gallery_top) {
            s_gallery_top = s_gallery_sel;
        }
        if (s_gallery_sel >= s_gallery_top + rows) {
            s_gallery_top = s_gallery_sel - rows + 1;
        }
        if (s_gallery_top < 0) {
            s_gallery_top = 0;
        }
        int label_cols = (w - 23 - 9) / 6;
        if (label_cols < 8) {
            label_cols = 8;
        }
        if (label_cols > 50) {
            label_cols = 50;
        }
        for (int row = 0; row < rows; row++) {
            int idx = s_gallery_top + row;
            if (idx >= count) {
                break;
            }
            int y = UI_LIST_TOP + row * row_h;
            int rh = row_h - 2;
            bool hi = (idx == s_gallery_sel);
            uint16_t bg = UI_CARD;
            if (hi) {
                st7735_blend_rect(&s_disp, 8, y, w - 16, rh, UI_SELECT,
                                  225);
                st7735_fill_rect(&s_disp, 8, y, 3, rh, UI_CYAN);
                st7735_fill_rect(&s_disp, 11, y, w - 19, 1,
                                 UI_SELECT_EDGE);
                bg = UI_SELECT;
            }
            int iy = y + (rh - 6) / 2;
            uint16_t icol = hi ? UI_CYAN : UI_ACCENT;
            st7735_fill_rect(&s_disp, 14, iy, 6, 6, icol);
            st7735_fill_rect(&s_disp, 16, iy + 2, 2, 2, bg);

            char label[64];
            snprintf(label, sizeof(label), "%s", s_gallery->items[idx].name);
            char *dot = strrchr(label, '.');
            if (dot != NULL) {
                *dot = '\0';
            }
            if ((int)strlen(label) > label_cols) {
                label[label_cols] = '\0';
            }
            int ty = y + (rh - 8) / 2;
            ui_draw_text(23, ty, label, UI_TEXT, bg, 1);
        }
    }

    if (touch_available()) {
        draw_touch_bar(k_gallery_btns, 5);
    } else {
        draw_footer("UP/DN A:VIEW B:BACK");
    }
    present_screen();
}

static void draw_gallery_view_screen(void)
{
    int w = (int)s_disp.width;
    int h = (int)s_disp.height;

    if (s_gallery_img_ok && s_gallery_pixels != NULL &&
        s_gallery_img_w > 0 && s_gallery_img_h > 0) {
        st7735_fill(&s_disp, ST_BLACK);
        int bottom = h - (touch_available() ? TOUCH_BAR_H : 14);
        int dw = w;
        int dh = (int)(((long)w * s_gallery_img_h) / s_gallery_img_w);
        if (dh > bottom) {
            dh = bottom;
            dw = (int)(((long)bottom * s_gallery_img_w) /
                       s_gallery_img_h);
        }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        int dx = (w - dw) / 2;
        int dy = (bottom - dh) / 2;
        st7735_draw_rgb565_image(&s_disp, dx, dy, dw, dh,
                                 s_gallery_pixels, s_gallery_img_w,
                                 s_gallery_img_h);
    } else {
        draw_background();
        draw_header("GALLERY", NULL);
        int top = UI_LIST_TOP - 2;
        draw_card(6, top, w - 12, content_bottom() - top);
        int cols = (w - 28) / 6;
        if (cols < 8) {
            cols = 8;
        }
        int y = top + 10;
        draw_clipped_text(14, y, cols, "CANNOT LOAD SCREENSHOT", UI_RED,
                          UI_CARD);
        y += 15;
        draw_wrapped_text(14, y, cols,
                          s_gallery_img_err[0] ? s_gallery_img_err
                                               : "Unknown error",
                          UI_TEXT, UI_CARD, content_bottom() - 6);
    }

    if (touch_available()) {
        draw_touch_bar(k_gallery_view_btns, 3);
    } else {
        draw_footer("L/R:PREV/NEXT B:BACK");
    }
    present_screen();
}

static void draw_library_screen(void)
{
    int w = (int)s_disp.width;
    draw_background();

    char counter[24] = "";
    if (s_roms->count > 0) {
        snprintf(counter, sizeof(counter), "%d/%d", s_selected + 1,
                 s_roms->count);
    }
    draw_header("GAME LIBRARY", counter);

    int card_y = UI_LIST_TOP - 2;
    int card_h = content_bottom() - card_y;
    draw_card(6, card_y, w - 12, card_h);

    int card_cols = (w - 28) / 6;
    if (card_cols < 8) {
        card_cols = 8;
    }
    if (s_roms->count == 0) {
        int y = card_y + 10;
        draw_clipped_text(14, y, card_cols, "NO GAMES FOUND",
                          UI_YELLOW, UI_CARD);
        y += 16;
        draw_clipped_text(14, y, card_cols, "Copy .gba .gb .gbc",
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
        draw_touch_bar(k_menu_btns, 6);
    } else {
        draw_footer("UP/DN A:OPEN B:BACK L:WIFI");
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
    const core_entry_t *core = NULL;
    if (rom != NULL && s_cores != NULL) {
        core = core_store_match_rom(s_cores, rom->name);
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
        draw_clipped_text(14, top + 10, cols, "No ROM selected",
                          UI_RED, UI_CARD);
    } else {
        int y = top + 4;
        draw_clipped_text(14, y, cols, "FILE", UI_MUTED, UI_CARD);
        y += 9;

        char line1[72], line2[72];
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
        ui_draw_text(14, y, line1, UI_TEXT, UI_CARD, 1);
        y += 9;
        if (line2[0]) {
            ui_draw_text(14, y, line2, UI_TEXT, UI_CARD, 1);
            y += 9;
        }
        y += 2;
        st7735_fill_rect(&s_disp, 14, y, w - 28, 1, UI_BORDER);
        y += 4;

        draw_clipped_text(14, y, 8, "SIZE", UI_MUTED, UI_CARD);
        char size_line[40];
        snprintf(size_line, sizeof(size_line), "%lu KB",
                 (unsigned long)((rom->size + 1023u) / 1024u));
        int vx = w - 14 - (int)strlen(size_line) * 6;
        if (vx > 64) {
            ui_draw_text(vx, y, size_line, UI_TEXT, UI_CARD, 1);
        }
        y += 10;

        draw_clipped_text(14, y, 8, "STORAGE", UI_MUTED, UI_CARD);
        const char *store = rom->from_flash ? "flash" : "microSD";
        uint16_t scolor = rom->from_flash ? UI_YELLOW : UI_GREEN;
        vx = w - 14 - (int)strlen(store) * 6;
        if (vx > 66) {
            ui_draw_text(vx, y, store, scolor, UI_CARD, 1);
        }
        y += 10;

        if (y + 8 <= content_bottom() - 2) {
            draw_clipped_text(14, y, 9, "SYSTEM", UI_MUTED, UI_CARD);
            const char *sys = core_system_for_file(rom->name);
            vx = w - 14 - (int)strlen(sys) * 6;
            if (vx > 66) {
                ui_draw_text(vx, y, sys, UI_CYAN, UI_CARD, 1);
            }
            y += 10;
        }
        if (y + 8 <= content_bottom() - 2) {
            char core_line[64];
            if (core == NULL) {
                snprintf(core_line, sizeof(core_line), "CORE none");
                draw_clipped_text(14, y, cols, core_line, UI_RED, UI_CARD);
            } else {
                snprintf(core_line, sizeof(core_line), "CORE %.20s",
                         core->manifest.name);
                draw_clipped_text(14, y, cols, core_line, UI_GREEN,
                                  UI_CARD);
            }
        }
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
        draw_touch_bar(k_sd_error_btns, 3);
    } else {
        draw_footer("A:RETRY L:WIFI B:HOME");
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

/* ---- Core manager ------------------------------------------------------ */

static void refresh_core_list(void)
{
    if (s_cores == NULL) {
        return;
    }
    core_store_scan(s_cores);
    if (s_cores->count <= 0) {
        s_core_sel = 0;
        s_core_top = 0;
    } else {
        if (s_core_sel >= s_cores->count) {
            s_core_sel = s_cores->count - 1;
        }
        if (s_core_sel < 0) {
            s_core_sel = 0;
        }
    }
}

static void core_ensure_visible(void)
{
    int rows = visible_rows();
    if (s_core_sel < s_core_top) {
        s_core_top = s_core_sel;
    }
    if (s_core_sel >= s_core_top + rows) {
        s_core_top = s_core_sel - rows + 1;
    }
    if (s_core_top < 0) {
        s_core_top = 0;
    }
}

static bool core_delete_entry(const core_entry_t *e, char *err,
                              size_t err_len)
{
    if (e == NULL) {
        return false;
    }
    if (e->builtin) {
        if (err != NULL && err_len > 0) {
            snprintf(err, err_len, "Built-in core");
        }
        return false;
    }
    if (e->from_inbox) {
        return core_package_delete_inbox(e->zip_name, err, err_len);
    }
    return core_package_uninstall(e->manifest.id, err, err_len);
}

static void draw_core_toast(int cols)
{
    if (s_core_msg[0] == '\0') {
        return;
    }
    int w = (int)s_disp.width;
    int y = content_bottom() - 13;
    if (y < UI_LIST_TOP) {
        y = UI_LIST_TOP;
    }
    st7735_blend_rect(&s_disp, 8, y, w - 16, 13, RGB565(20, 34, 62), 245);
    st7735_fill_rect(&s_disp, 8, y, w - 16, 1, UI_BORDER);
    if (cols < 6) {
        cols = 6;
    }
    draw_clipped_text(12, y + 3, cols - 1, s_core_msg, UI_YELLOW,
                      RGB565(20, 34, 62));
}

static void draw_cores_screen(void)
{
    int w = (int)s_disp.width;
    draw_background();

    int count = s_cores != NULL ? s_cores->count : 0;
    char counter[24] = "";
    if (count > 0) {
        snprintf(counter, sizeof(counter), "%d/%d", s_core_sel + 1, count);
    }
    draw_header("CORE MANAGER", counter);

    int card_y = UI_LIST_TOP - 2;
    int card_h = content_bottom() - card_y;
    draw_card(6, card_y, w - 12, card_h);

    int card_cols = (w - 28) / 6;
    if (card_cols < 8) {
        card_cols = 8;
    }
    if (s_cores == NULL) {
        draw_clipped_text(14, card_y + 10, card_cols, "Out of memory",
                          UI_RED, UI_CARD);
    } else if (count == 0) {
        int y = card_y + 10;
        draw_clipped_text(14, y, card_cols, "NO CORES FOUND",
                          UI_YELLOW, UI_CARD);
        y += 14;
        draw_clipped_text(14, y, card_cols, "Use SYNC or WiFi upload",
                          UI_MUTED, UI_CARD);
    } else {
        core_ensure_visible();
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
            int idx = s_core_top + row;
            if (idx >= count) {
                break;
            }
            const core_entry_t *e = &s_cores->items[idx];
            int y = UI_LIST_TOP + row * row_h;
            int rh = row_h - 2;
            bool hi = (idx == s_core_sel);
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
            if (!e->valid) {
                icol = UI_RED;
            } else if (e->from_inbox) {
                icol = UI_YELLOW;
            }
            st7735_fill_rect(&s_disp, 14, iy, 6, 6, icol);
            st7735_fill_rect(&s_disp, 16, iy + 4, 2, 2, bg);

            char label[80];
            if (e->builtin) {
                snprintf(label, sizeof(label), "%s", e->manifest.name);
            } else if (e->from_inbox) {
                snprintf(label, sizeof(label), "%.15s [I]", e->manifest.name);
            } else {
                snprintf(label, sizeof(label), "%.16s %.7s", e->manifest.name,
                         e->manifest.version);
            }
            uint16_t col = UI_TEXT;
            if (!e->valid) {
                col = UI_RED;
            } else if (e->from_inbox) {
                col = UI_YELLOW;
            }
            int ty = y + (rh - 8) / 2;
            draw_clipped_text(23, ty, label_cols, label, col, bg);
        }
    }

    draw_core_toast(card_cols);
    if (touch_available()) {
        draw_touch_bar(k_core_btns, 6);
    } else {
        draw_footer("A:OPEN B:BACK SEL:SYNC L:DEL");
    }
    present_screen();
}

static void draw_core_progress_screen(const char *title, const char *label,
                                      int pct)
{
    int w = (int)s_disp.width;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    draw_background();
    draw_header("CORE MANAGER", NULL);
    int top = s_disp.height >= 150 ? 36 : 22;
    int card_h = s_disp.height >= 150 ? 76 : 70;
    draw_card(6, top, w - 12, card_h);
    int cols = (w - 28) / 6;
    if (cols < 8) cols = 8;
    int y = top + 8;
    draw_clipped_text(14, y, cols, title != NULL ? title : "CORE",
                      UI_CYAN, UI_CARD);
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
    ui_draw_text(14, top + 56, pct_buf, UI_GREEN, UI_CARD, 1);
    draw_footer("PLEASE WAIT");
    present_screen();
}

static void draw_core_detail_screen(void)
{
    int w = (int)s_disp.width;
    const core_entry_t *e = &s_core_view;
    draw_background();
    const char *status = e->builtin ? "BUILT-IN"
                                     : (e->from_inbox ? "INBOX"
                                                      : (e->valid ? "INSTALLED"
                                                                  : "INVALID"));
    draw_header("CORE DETAIL", status);

    int top = UI_LIST_TOP - 2;
    draw_card(6, top, w - 12, content_bottom() - top);
    int cols = (w - 28) / 6;
    if (cols < 8) cols = 8;

    int y = top + 5;
    draw_clipped_text(14, y, cols, e->manifest.name, UI_CYAN, UI_CARD);
    y += 10;
    char line[96];
    if (e->builtin) {
        snprintf(line, sizeof(line), "version built-in");
    } else {
        snprintf(line, sizeof(line), "v%.12s  ABI %lu", e->manifest.version,
                 (unsigned long)e->manifest.abi);
    }
    draw_clipped_text(14, y, cols, line, UI_TEXT, UI_CARD);
    y += 10;
    st7735_fill_rect(&s_disp, 14, y, w - 28, 1, UI_BORDER);
    y += 4;

    if (e->manifest.system_count > 0) {
        char sys[48] = "";
        size_t o = 0;
        for (int i = 0; i < e->manifest.system_count && o + 8 < sizeof(sys);
             i++) {
            o += (size_t)snprintf(sys + o, sizeof(sys) - o, "%s%s",
                                  i > 0 ? "/" : "",
                                  e->manifest.systems[i]);
        }
        snprintf(line, sizeof(line), "SYS %s", sys);
        draw_clipped_text(14, y, cols, line, UI_MUTED, UI_CARD);
        y += 9;
    }
    if (e->manifest.ext_count > 0) {
        char exts[56] = "";
        size_t o = 0;
        for (int i = 0; i < e->manifest.ext_count && o + 8 < sizeof(exts);
             i++) {
            o += (size_t)snprintf(exts + o, sizeof(exts) - o, "%s%s",
                                  i > 0 ? " " : "",
                                  e->manifest.extensions[i]);
        }
        snprintf(line, sizeof(line), "EXT %s", exts);
        draw_clipped_text(14, y, cols, line, UI_MUTED, UI_CARD);
        y += 9;
    }
    if (e->installed && !e->builtin && e->valid) {
        bool on = core_runtime_touch_get(e->manifest.id);
        snprintf(line, sizeof(line), "Touch pad: %s", on ? "ON" : "OFF");
        draw_clipped_text(14, y, cols, line,
                          on ? UI_GREEN : UI_MUTED, UI_CARD);
        y += 10;
    }
    if (!e->valid) {
        draw_wrapped_text(14, y, cols,
                          e->error[0] ? e->error : "Invalid core package",
                          UI_RED, UI_CARD,
                          content_bottom() - (s_core_msg[0] ? 16 : 4));
    } else if (e->manifest.description[0] != '\0') {
        draw_wrapped_text(14, y, cols, e->manifest.description, UI_MUTED,
                          UI_CARD,
                          content_bottom() - (s_core_msg[0] ? 16 : 4));
    }

    draw_core_toast(cols);
    if (touch_available()) {
        touch_btn_t btns[3];
        int count = 1;
        if (e->builtin) {
            btns[0].wide = "BACK";
            btns[0].compact = "BK";
            btns[0].primary = true;
            count = 1;
        } else {
            const char *wide = "N/A";
            const char *comp = "--";
            bool primary = false;
            if (e->from_inbox && e->valid) {
                wide = "INSTALL";
                comp = "INS";
                primary = true;
            } else if (e->installed && e->valid) {
                bool on = core_runtime_touch_get(e->manifest.id);
                wide = on ? "TOUCH ON" : "TOUCH OFF";
                comp = on ? "TP+" : "TP-";
                primary = true;
            }
            btns[0].wide = wide;
            btns[0].compact = comp;
            btns[0].primary = primary;
            btns[1].wide = "DELETE";
            btns[1].compact = "DEL";
            btns[1].primary = false;
            btns[2].wide = "BACK";
            btns[2].compact = "BK";
            btns[2].primary = false;
            count = 3;
        }
        draw_touch_bar(btns, count);
    } else {
        draw_footer("A:ACTION B:BACK SEL:DEL");
    }
    present_screen();
}

typedef struct {
    bool done;
    bool ok;
    int installed;
    int updated;
    char label[64];
    char err[96];
    int pct;
    uint32_t generation;
} core_sync_state_t;

static core_sync_state_t s_core_sync_state;
static portMUX_TYPE s_core_sync_mux = portMUX_INITIALIZER_UNLOCKED;

static void core_sync_worker_progress(const char *label, int pct, void *ctx)
{
    (void)ctx;
    taskENTER_CRITICAL(&s_core_sync_mux);
    if (label != NULL) {
        snprintf(s_core_sync_state.label, sizeof(s_core_sync_state.label),
                 "%s", label);
    }
    s_core_sync_state.pct = pct;
    s_core_sync_state.generation++;
    taskEXIT_CRITICAL(&s_core_sync_mux);
}

static void core_sync_worker(void *arg)
{
    (void)arg;
    int installed = 0;
    int updated = 0;
    char err[96] = "";
    bool ok = core_remote_sync(RETRO_CORE_REGISTRY_URL,
                               core_sync_worker_progress, NULL,
                               &installed, &updated, err, sizeof(err));
    ESP_LOGI(TAG, "core sync %s: worker stack high-water %u bytes",
             ok ? "ok" : "failed",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));

    taskENTER_CRITICAL(&s_core_sync_mux);
    s_core_sync_state.ok = ok;
    s_core_sync_state.installed = installed;
    s_core_sync_state.updated = updated;
    snprintf(s_core_sync_state.err, sizeof(s_core_sync_state.err), "%s",
             err);
    if (ok) {
        s_core_sync_state.pct = 100;
    }
    s_core_sync_state.generation++;
    s_core_sync_state.done = true;
    taskEXIT_CRITICAL(&s_core_sync_mux);
    vTaskSuspend(NULL);
}

static void core_manager_sync(void)
{
    s_core_msg[0] = '\0';
    if (s_cores == NULL) {
        return;
    }
    if (!sd_card_is_mounted()) {
        snprintf(s_core_msg, sizeof(s_core_msg), "No SD card mounted");
        draw_cores_screen();
        return;
    }
    if (!wifi_portal_has_sta_config()) {
        snprintf(s_core_msg, sizeof(s_core_msg),
                 "Set WiFi in Settings first");
        draw_cores_screen();
        return;
    }

    taskENTER_CRITICAL(&s_core_sync_mux);
    memset(&s_core_sync_state, 0, sizeof(s_core_sync_state));
    snprintf(s_core_sync_state.label, sizeof(s_core_sync_state.label),
             "Starting WiFi...");
    s_core_sync_state.pct = 2;
    taskEXIT_CRITICAL(&s_core_sync_mux);

    draw_core_progress_screen("SYNCING CORES", "Starting WiFi...", 2);
    /* Bring WiFi up on the main task before allocating the sync worker.
     * esp_wifi_init needs a sizeable chunk of internal RAM; initialising it
     * after reserving a large internal worker stack can fail with ESP_ERR_NO_MEM
     * ("WiFi init failed").  The main task's 8 KB stack is already enough for
     * init/join (only the HTTPS transfer needs the larger worker stack). */
    char wifi_err[64] = "";
    if (!wifi_portal_start_sta(sd_card_is_mounted(), wifi_err,
                               sizeof(wifi_err))) {
        snprintf(s_core_msg, sizeof(s_core_msg), "WiFi: %.60s",
                 wifi_err[0] ? wifi_err : "start failed");
        draw_cores_screen();
        return;
    }
    /* WiFi is already up and initialised, so the worker only performs HTTP/TLS
     * and SD-card file I/O; it must never touch NVS or the SPI flash (flash
     * cache-off operations cannot access a PSRAM stack).  Keeping the stack in
     * PSRAM preserves the ~20 KB of internal RAM that TLS/AES still need. */
    TaskHandle_t task = NULL;
    BaseType_t created = pdFAIL;
    size_t chosen_stack = 0;
    static const size_t k_sync_stack_sizes[] = {32768, 24576};
    for (size_t i = 0;
         i < sizeof(k_sync_stack_sizes) / sizeof(k_sync_stack_sizes[0]); i++) {
        task = NULL;
        created = xTaskCreateWithCaps(
            core_sync_worker, "core_sync", k_sync_stack_sizes[i], NULL, 5,
            &task, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (created == pdPASS && task != NULL) {
            chosen_stack = k_sync_stack_sizes[i];
            break;
        }
    }
    if (created != pdPASS || task == NULL) {
        ESP_LOGE(TAG, "core sync worker alloc failed; PSRAM free=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM |
                                                   MALLOC_CAP_8BIT));
        wifi_portal_stop();
        snprintf(s_core_msg, sizeof(s_core_msg), "Out of memory");
        draw_cores_screen();
        return;
    }
    ESP_LOGI(TAG, "core sync worker started (stack=%u, PSRAM=%u, internal=%u)",
             (unsigned)chosen_stack,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM |
                                               MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL |
                                               MALLOC_CAP_8BIT));

    uint32_t shown_generation = 0;
    bool done = false;
    bool ok = false;
    int installed = 0;
    int updated = 0;
    char err[96] = "";
    for (;;) {
        char label[64];
        int pct;
        uint32_t generation;
        taskENTER_CRITICAL(&s_core_sync_mux);
        done = s_core_sync_state.done;
        ok = s_core_sync_state.ok;
        installed = s_core_sync_state.installed;
        updated = s_core_sync_state.updated;
        snprintf(err, sizeof(err), "%s", s_core_sync_state.err);
        snprintf(label, sizeof(label), "%s", s_core_sync_state.label);
        pct = s_core_sync_state.pct;
        generation = s_core_sync_state.generation;
        taskEXIT_CRITICAL(&s_core_sync_mux);
        if (done) {
            break;
        }
        if (generation != shown_generation) {
            shown_generation = generation;
            draw_core_progress_screen("SYNCING CORES", label, pct);
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    vTaskDeleteWithCaps(task);
    wifi_portal_stop();

    refresh_core_list();
    if (ok) {
        if (installed > 0 || updated > 0) {
            snprintf(s_core_msg, sizeof(s_core_msg),
                     "Installed %d updated %d", installed, updated);
        } else {
            snprintf(s_core_msg, sizeof(s_core_msg), "Cores up to date");
        }
    } else {
        snprintf(s_core_msg, sizeof(s_core_msg), "Sync: %.70s",
                 err[0] ? err : "failed");
    }
    draw_cores_screen();
}

static void open_core_detail(int idx)
{
    if (s_cores == NULL || idx < 0 || idx >= s_cores->count) {
        return;
    }
    s_core_sel = idx;
    s_core_view = s_cores->items[idx];
    s_core_msg[0] = '\0';
    s_screen = SCREEN_CORE_DETAIL;
    draw_core_detail_screen();
}

static void open_core_manager(void)
{
    s_core_msg[0] = '\0';
    refresh_core_list();
    s_screen = SCREEN_CORES;
    draw_cores_screen();
}

static void delete_selected_core(void)
{
    if (s_cores == NULL || s_cores->count <= 0) {
        return;
    }
    const core_entry_t *e = &s_cores->items[s_core_sel];
    char err[96] = "";
    char name[48];
    snprintf(name, sizeof(name), "%.40s", e->manifest.name);
    if (core_delete_entry(e, err, sizeof(err))) {
        snprintf(s_core_msg, sizeof(s_core_msg), "Removed %.60s", name);
        refresh_core_list();
    } else {
        snprintf(s_core_msg, sizeof(s_core_msg), "%.80s", err);
    }
    draw_cores_screen();
}

static void core_detail_primary_action(void)
{
    core_entry_t *e = &s_core_view;
    if (e->builtin) {
        s_screen = SCREEN_CORES;
        draw_cores_screen();
        return;
    }
    if (e->from_inbox && e->valid) {
        draw_core_progress_screen("INSTALLING CORE", e->manifest.name, 40);
        core_entry_t installed;
        char err[96] = "";
        bool ok = core_package_install_zip(e->zip_path, &installed, err,
                                           sizeof(err));
        if (ok) {
            char zname[128];
            snprintf(zname, sizeof(zname), "%.120s", e->zip_name);
            (void)core_package_delete_inbox(zname, NULL, 0);
            refresh_core_list();
            s_core_view = installed;
            snprintf(s_core_msg, sizeof(s_core_msg), "Installed %.60s",
                     installed.manifest.name);
        } else {
            snprintf(s_core_msg, sizeof(s_core_msg), "Fail: %.80s", err);
        }
        draw_core_detail_screen();
    } else if (e->installed && e->valid) {
        bool on = core_runtime_touch_get(e->manifest.id);
        core_runtime_touch_set(e->manifest.id, !on);
        snprintf(s_core_msg, sizeof(s_core_msg), "Touch pad %s",
                 !on ? "ON" : "OFF");
        draw_core_detail_screen();
    } else {
        snprintf(s_core_msg, sizeof(s_core_msg), "Invalid package");
        draw_core_detail_screen();
    }
}

static void delete_view_core(void)
{
    char err[96] = "";
    char name[48];
    snprintf(name, sizeof(name), "%.40s", s_core_view.manifest.name);
    if (core_delete_entry(&s_core_view, err, sizeof(err))) {
        snprintf(s_core_msg, sizeof(s_core_msg), "Removed %.60s", name);
        refresh_core_list();
        s_screen = SCREEN_CORES;
        draw_cores_screen();
    } else {
        snprintf(s_core_msg, sizeof(s_core_msg), "%.80s", err);
        draw_core_detail_screen();
    }
}

static void draw_current_screen(void)
{
    switch (s_screen) {
    case SCREEN_HOME:     draw_home_screen(); break;
    case SCREEN_LIBRARY:  draw_library_screen(); break;
    case SCREEN_DETAIL:   draw_detail_screen(); break;
    case SCREEN_LAUNCH:   draw_launch_screen(); break;
    case SCREEN_SD_ERROR: draw_sd_error_screen(); break;
    case SCREEN_PORTAL: {
        wifi_portal_status_t st;
        wifi_portal_get_status(&st);
        draw_portal_screen(&st);
        break;
    }
    case SCREEN_SETTINGS: draw_settings_screen(); break;
    case SCREEN_WIFI:     draw_wifi_screen(); break;
    case SCREEN_GALLERY:  draw_gallery_screen(); break;
    case SCREEN_GALLERY_VIEW: draw_gallery_view_screen(); break;
    case SCREEN_CORES:    draw_cores_screen(); break;
    case SCREEN_CORE_DETAIL: draw_core_detail_screen(); break;
    default:              draw_home_screen(); break;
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
        s_sd_mounted = sd_card_is_mounted();
        s_sd_err = s_sd_mounted ? ESP_OK : sd_card_last_error();
    } else {
        memset(s_roms, 0, sizeof(*s_roms));
        s_sd_err = sd_card_last_error();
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
            snprintf(e->ext, sizeof(e->ext), ".gba");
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
        } else {
            ESP_LOGW(TAG, "SD: filesystem info failed; verifying card");
            sd_card_note_io_failure("filesystem info");
        }
    }
    refresh_rom_list();
    refresh_core_list();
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
    const rom_entry_t *rom = &s_roms->items[s_selected];
    if (s_cores == NULL) {
        refresh_core_list();
    }
    const core_entry_t *core = s_cores != NULL
                                   ? core_store_match_rom(s_cores, rom->name)
                                   : NULL;
    bool is_gba = strcasecmp(rom->ext, ".gba") == 0;
    if (core == NULL && !is_gba) {
        s_screen = SCREEN_LAUNCH;
        snprintf(s_launch_err, sizeof(s_launch_err),
                 "No core installed for %s", core_system_for_file(rom->name));
        draw_launch_screen();
        return;
    }
    s_screen = SCREEN_LAUNCH;
    s_launch_err[0] = '\0';
    draw_progress_screen("Starting...", 0);
    char err[96] = {0};
    if (core != NULL && !core->builtin) {
        bool ok = core_runtime_run(&s_disp, core, rom->name,
                                   launch_progress_cb, NULL,
                                   err, sizeof(err));
        if (!ok) {
            snprintf(s_launch_err, sizeof(s_launch_err), "%s",
                     err[0] ? err : "Core launch failed");
            ESP_LOGE(TAG, "core launch failed: %s", s_launch_err);
            if (!sd_card_is_mounted()) {
                s_sd_mounted = false;
                s_sd_err = sd_card_last_error();
                refresh_rom_list();
                refresh_core_list();
            }
            draw_launch_screen();
        } else {
            s_screen = SCREEN_LIBRARY;
            refresh_rom_list();
            draw_library_screen();
        }
        return;
    }
    bool started = gba_runner_run(
        &s_disp, rom->name,
        launch_progress_cb, NULL, err, sizeof(err));
    if (!started) {
        snprintf(s_launch_err, sizeof(s_launch_err), "%s",
                 err[0] ? err : "Launch failed");
        ESP_LOGE(TAG, "launch failed: %s", s_launch_err);
        if (!sd_card_is_mounted()) {
            s_sd_mounted = false;
            s_sd_err = sd_card_last_error();
            refresh_rom_list();
            refresh_core_list();
        }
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
    s_portal_back = (s_screen == SCREEN_LIBRARY) ? SCREEN_LIBRARY
                                                 : SCREEN_HOME;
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
        s_screen = SCREEN_LIBRARY;
    } else {
        mount_and_scan();
        if (s_roms->count > 0 || s_sd_mounted) {
            s_screen = SCREEN_LIBRARY;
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
    refresh_core_list();
    s_screen = s_portal_back == SCREEN_LIBRARY ? SCREEN_LIBRARY
                                               : SCREEN_HOME;
    draw_current_screen();
}

static void settings_toggle_audio(void)
{
    if (audio_hardware_available()) {
        audio_set_enabled(!audio_is_enabled());
    }
    draw_settings_screen();
}

static void settings_adjust(int delta)
{
    if (s_settings_sel == SETTINGS_ROW_AUDIO) {
        if (audio_hardware_available() && delta != 0) {
            audio_set_enabled(delta > 0);
        }
    } else if (s_settings_sel == SETTINGS_ROW_VOLUME) {
        if (audio_hardware_available() && audio_is_enabled()) {
            audio_adjust_volume(delta);
        }
    } else if (s_settings_sel == SETTINGS_ROW_BRIGHTNESS &&
               s_disp.bl >= 0) {
        brightness_set(s_brightness + delta);
    }
    draw_settings_screen();
}

/* ---- Settings: WiFi actions -------------------------------------------- */

static void wifi_kbd_reset(void)
{
    s_wifi_kbd_row = 0;
    s_wifi_kbd_col = 0;
    s_wifi_kbd_page = 0;
    s_wifi_kbd_shift = false;
    s_wifi_msg[0] = '\0';
}

static void open_wifi_screen(void)
{
    s_wifi_view = WIFI_VIEW_LIST;
    s_wifi_msg[0] = '\0';
    s_wifi_top = 0;
    if (s_wifi_sel < 0) {
        s_wifi_sel = 0;
    }
    if (s_wifi_sel >= s_wifi_scan.count) {
        s_wifi_sel = 0;
    }
    s_screen = SCREEN_WIFI;
    draw_wifi_screen();
}

static void wifi_back_to_settings(void)
{
    s_screen = SCREEN_SETTINGS;
    s_settings_sel = SETTINGS_ROW_WIFI;
    draw_settings_screen();
}

static void wifi_edit_insert(char ch)
{
    char *buf = s_wifi_view == WIFI_VIEW_SSID ? s_wifi_edit_ssid
                                              : s_wifi_edit_pass;
    int max = s_wifi_view == WIFI_VIEW_SSID ? 32 : 64;
    int len = (int)strlen(buf);
    if (len >= max) {
        snprintf(s_wifi_msg, sizeof(s_wifi_msg), "Maximum length %d", max);
        return;
    }
    if (s_wifi_kbd_shift && ch >= 'a' && ch <= 'z') {
        ch = (char)(ch - 'a' + 'A');
    }
    buf[len] = ch;
    buf[len + 1] = '\0';
    s_wifi_msg[0] = '\0';
}

static void wifi_kbd_delete(void)
{
    char *buf = s_wifi_view == WIFI_VIEW_SSID ? s_wifi_edit_ssid
                                              : s_wifi_edit_pass;
    int len = (int)strlen(buf);
    if (len > 0) {
        buf[len - 1] = '\0';
    }
    s_wifi_msg[0] = '\0';
}

static void wifi_kbd_activate(int row, int col)
{
    if (row < 0 || row >= WIFI_KBD_ROWS || col < 0 || col >= WIFI_KBD_COLS) {
        return;
    }
    const char (*layout)[WIFI_KBD_COLS + 1] =
        s_wifi_kbd_page == 0 ? k_wifi_kbd_letters : k_wifi_kbd_symbols;
    char ch = layout[row][col];
    if (ch == '\0') {
        return;
    }
    s_wifi_kbd_row = row;
    s_wifi_kbd_col = col;
    wifi_edit_insert(ch);
    draw_wifi_screen();
}

static bool wifi_load_saved_password(const char *ssid)
{
    char saved_ssid[33] = "";
    char saved_pass[65] = "";
    if (ssid != NULL && ssid[0] != '\0' &&
        wifi_portal_get_credentials(saved_ssid, sizeof(saved_ssid),
                                    saved_pass, sizeof(saved_pass), NULL) &&
        strcmp(saved_ssid, ssid) == 0 && saved_pass[0] != '\0') {
        snprintf(s_wifi_edit_pass, sizeof(s_wifi_edit_pass), "%s",
                 saved_pass);
        return true;
    }
    s_wifi_edit_pass[0] = '\0';
    return false;
}

static void wifi_kbd_submit(void)
{
    if (s_wifi_view == WIFI_VIEW_SSID) {
        if (s_wifi_edit_ssid[0] == '\0') {
            snprintf(s_wifi_msg, sizeof(s_wifi_msg), "Enter network name");
            draw_wifi_screen();
            return;
        }
        s_wifi_view = WIFI_VIEW_PASS;
        bool prefilled = wifi_load_saved_password(s_wifi_edit_ssid);
        wifi_kbd_reset();
        if (prefilled) {
            snprintf(s_wifi_msg, sizeof(s_wifi_msg),
                     "Saved password loaded; tap OK");
        }
        draw_wifi_screen();
        return;
    }
    if (s_wifi_view != WIFI_VIEW_PASS) {
        return;
    }
    int plen = (int)strlen(s_wifi_edit_pass);
    if (plen > 0 && plen < 8) {
        snprintf(s_wifi_msg, sizeof(s_wifi_msg),
                 "Password needs 8+ chars");
        draw_wifi_screen();
        return;
    }
    char ssid[33];
    snprintf(ssid, sizeof(ssid), "%s", s_wifi_edit_ssid);
    snprintf(s_wifi_msg, sizeof(s_wifi_msg), "Connecting to %.28s...", ssid);
    draw_wifi_screen();
    char ip[16] = "";
    char err[56] = "";
    bool ok = wifi_portal_connect_save(ssid, s_wifi_edit_pass, ip,
                                       sizeof(ip), err, sizeof(err));
    if (ok) {
        memset(s_wifi_edit_pass, 0, sizeof(s_wifi_edit_pass));
        s_wifi_view = WIFI_VIEW_LIST;
        if (ip[0] != '\0') {
            snprintf(s_wifi_msg, sizeof(s_wifi_msg), "Joined %.28s %.15s",
                     ssid, ip);
        } else {
            snprintf(s_wifi_msg, sizeof(s_wifi_msg), "Saved %.32s", ssid);
        }
    } else {
        snprintf(s_wifi_msg, sizeof(s_wifi_msg), "%.55s",
                 err[0] != '\0' ? err : "WiFi join failed");
    }
    draw_wifi_screen();
}

static void wifi_select_network(int idx)
{
    if (idx < 0 || idx >= s_wifi_scan.count) {
        return;
    }
    s_wifi_sel = idx;
    snprintf(s_wifi_edit_ssid, sizeof(s_wifi_edit_ssid), "%s",
             s_wifi_scan.items[idx].ssid);
    bool prefilled = wifi_load_saved_password(s_wifi_edit_ssid);
    wifi_kbd_reset();
    if (prefilled) {
        snprintf(s_wifi_msg, sizeof(s_wifi_msg),
                 "Saved password loaded; tap OK");
    }
    s_wifi_view = WIFI_VIEW_PASS;
    draw_wifi_screen();
}

static void wifi_start_manual(void)
{
    char saved[33] = "";
    char saved_pass[65] = "";
    if (wifi_portal_get_credentials(saved, sizeof(saved), saved_pass,
                                    sizeof(saved_pass), NULL)) {
        snprintf(s_wifi_edit_ssid, sizeof(s_wifi_edit_ssid), "%s", saved);
        snprintf(s_wifi_edit_pass, sizeof(s_wifi_edit_pass), "%s",
                 saved_pass);
    } else {
        s_wifi_edit_ssid[0] = '\0';
        s_wifi_edit_pass[0] = '\0';
    }
    wifi_kbd_reset();
    s_wifi_view = WIFI_VIEW_SSID;
    draw_wifi_screen();
}

static void wifi_list_scan(void)
{
    snprintf(s_wifi_msg, sizeof(s_wifi_msg), "Scanning...");
    draw_wifi_screen();
    wifi_scan_list_t list;
    char err[48] = "";
    if (wifi_portal_scan(&list, err, sizeof(err))) {
        s_wifi_scan = list;
        s_wifi_sel = 0;
        s_wifi_top = 0;
        if (list.count > 0) {
            snprintf(s_wifi_msg, sizeof(s_wifi_msg), "Found %d networks",
                     list.count);
        } else {
            snprintf(s_wifi_msg, sizeof(s_wifi_msg), "No networks found");
        }
    } else {
        snprintf(s_wifi_msg, sizeof(s_wifi_msg), "Scan: %.50s",
                 err[0] != '\0' ? err : "failed");
    }
    draw_wifi_screen();
}

static void wifi_list_forget(void)
{
    char err[48] = "";
    if (wifi_portal_forget(err, sizeof(err))) {
        snprintf(s_wifi_msg, sizeof(s_wifi_msg), "Saved WiFi cleared");
    } else {
        snprintf(s_wifi_msg, sizeof(s_wifi_msg), "Forget: %.45s",
                 err[0] != '\0' ? err : "failed");
    }
    draw_wifi_screen();
}

static int wifi_list_row_at(int y)
{
    int list_top = 46;
    int row_h = s_disp.width < 200 ? 14 : 15;
    int rows = (content_bottom() - list_top) / row_h;
    if (y < list_top || y >= content_bottom()) {
        return -1;
    }
    int row = (y - list_top) / row_h;
    int idx = s_wifi_top + row;
    if (row < 0 || row >= rows || idx >= s_wifi_scan.count) {
        return -1;
    }
    return idx;
}

static void gallery_scan_list(void)
{
    if (s_gallery == NULL) {
        return;
    }
    if (screenshot_scan(s_gallery) < 0) {
        memset(s_gallery, 0, sizeof(*s_gallery));
    }
    s_sd_mounted = sd_card_is_mounted();
    s_sd_err = s_sd_mounted ? ESP_OK : sd_card_last_error();
    if (s_gallery->count <= 0) {
        s_gallery_sel = 0;
        s_gallery_top = 0;
    } else {
        if (s_gallery_sel >= s_gallery->count) {
            s_gallery_sel = s_gallery->count - 1;
        }
        if (s_gallery_sel < 0) {
            s_gallery_sel = 0;
        }
    }
}

static bool gallery_load_selected(void)
{
    s_gallery_img_ok = false;
    s_gallery_img_w = 0;
    s_gallery_img_h = 0;
    s_gallery_img_err[0] = '\0';
    if (s_gallery == NULL || s_gallery->count <= 0) {
        snprintf(s_gallery_img_err, sizeof(s_gallery_img_err),
                 "No screenshots");
        return false;
    }
    if (s_gallery_pixels == NULL) {
        size_t bytes = (size_t)SCREENSHOT_MAX_WIDTH *
                       (size_t)SCREENSHOT_MAX_HEIGHT * sizeof(uint16_t);
        s_gallery_pixels = (uint16_t *)heap_caps_malloc(
            bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_gallery_pixels == NULL) {
            s_gallery_pixels = (uint16_t *)heap_caps_malloc(
                bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (s_gallery_pixels == NULL) {
            snprintf(s_gallery_img_err, sizeof(s_gallery_img_err),
                     "No memory for image");
            return false;
        }
    }
    char err[64] = {0};
    bool ok = screenshot_load_bmp(
        s_gallery->items[s_gallery_sel].name, s_gallery_pixels,
        SCREENSHOT_MAX_WIDTH, SCREENSHOT_MAX_HEIGHT,
        &s_gallery_img_w, &s_gallery_img_h, err, sizeof(err));
    if (!ok) {
        s_sd_mounted = sd_card_is_mounted();
        if (!s_sd_mounted) {
            s_sd_err = sd_card_last_error();
            snprintf(s_gallery_img_err, sizeof(s_gallery_img_err),
                     "SD card not mounted");
        } else {
            snprintf(s_gallery_img_err, sizeof(s_gallery_img_err), "%s",
                     err[0] ? err : "Cannot load image");
        }
        return false;
    }
    s_gallery_img_ok = true;
    return true;
}

static void open_gallery_view(void)
{
    if (s_gallery == NULL || s_gallery->count <= 0) {
        return;
    }
    gallery_load_selected();
    s_screen = SCREEN_GALLERY_VIEW;
    draw_gallery_view_screen();
}

static void gallery_move_view(int dir)
{
    if (s_gallery == NULL || s_gallery->count <= 0) {
        return;
    }
    int n = s_gallery->count;
    s_gallery_sel = (s_gallery_sel + dir + n) % n;
    gallery_load_selected();
    draw_gallery_view_screen();
}

static void open_gallery(void)
{
    s_gallery_sel = 0;
    s_gallery_top = 0;
    s_gallery_img_ok = false;
    s_gallery_img_err[0] = '\0';
    gallery_scan_list();
    s_screen = SCREEN_GALLERY;
    draw_gallery_screen();
}

static void gallery_rescan(void)
{
    if (!sd_card_is_mounted()) {
        mount_and_scan();
    }
    gallery_scan_list();
    draw_gallery_screen();
}

/* Called from the idle loop when the card that was mounted at boot stops
 * responding (power dip, loose jumper, card removed). The mount is already
 * torn down by sd_card_check_alive(); update local state and leave screens
 * that depend on the card in a recoverable state. */
static void handle_sd_loss(void)
{
    s_sd_mounted = sd_card_is_mounted();
    s_sd_err = sd_card_last_error();
    ESP_LOGE(TAG, "SD card lost at runtime: %s (0x%x)",
             esp_err_to_name(s_sd_err), (unsigned)s_sd_err);
    refresh_rom_list();
    refresh_core_list();
    gallery_scan_list();
    if (s_screen == SCREEN_LIBRARY || s_screen == SCREEN_DETAIL) {
        s_screen = SCREEN_SD_ERROR;
        draw_current_screen();
    } else if (s_screen == SCREEN_GALLERY) {
        draw_gallery_screen();
    } else if (s_screen == SCREEN_GALLERY_VIEW) {
        s_screen = SCREEN_GALLERY;
        draw_gallery_screen();
    } else if (s_screen == SCREEN_CORES ||
               s_screen == SCREEN_CORE_DETAIL ||
               s_screen == SCREEN_WIFI) {
        s_screen = SCREEN_HOME;
        draw_home_screen();
    }
}

static void open_home_item(int idx)
{
    if (idx < 0 || idx >= HOME_ITEM_COUNT) {
        return;
    }
    if (idx == 0) {
        s_screen = SCREEN_LIBRARY;
        draw_library_screen();
    } else if (idx == 1) {
        open_core_manager();
    } else if (idx == 2) {
        s_screen = SCREEN_SETTINGS;
        draw_settings_screen();
    } else {
        open_gallery();
    }
}

static void handle_touch(int x, int y)
{
    switch (s_screen) {
    case SCREEN_HOME: {
        int b = touch_bar_hit(x, y, 3);
        if (b == 0) {
            s_home_sel = (s_home_sel + HOME_ITEM_COUNT - 1) % HOME_ITEM_COUNT;
            draw_home_screen();
            return;
        }
        if (b == 1) {
            s_home_sel = (s_home_sel + 1) % HOME_ITEM_COUNT;
            draw_home_screen();
            return;
        }
        if (b == 2) {
            open_home_item(s_home_sel);
            return;
        }
        int item = home_item_at(y);
        if (item >= 0) {
            s_home_sel = item;
            open_home_item(item);
        }
        break;
    }
    case SCREEN_LIBRARY: {
        int b = touch_bar_hit(x, y, 6);
        if (b == 0) {
            if (s_roms->count > 0) {
                s_selected = (s_selected + s_roms->count - 1) % s_roms->count;
                draw_library_screen();
            }
            return;
        }
        if (b == 1) {
            if (s_roms->count > 0) {
                s_selected = (s_selected + 1) % s_roms->count;
                draw_library_screen();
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
            s_screen = SCREEN_HOME;
            draw_home_screen();
            return;
        }
        if (b == 4) {
            menu_rescan();
            return;
        }
        if (b == 5) {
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
            s_screen = SCREEN_LIBRARY;
            draw_library_screen();
            return;
        }
        if (s_roms->count > 0) {
            if (y >= (int)s_disp.height / 2) {
                launch_selected_rom();
            } else {
                s_screen = SCREEN_LIBRARY;
                draw_library_screen();
            }
        }
        break;
    }
    case SCREEN_LAUNCH:
        s_screen = SCREEN_DETAIL;
        draw_detail_screen();
        break;
    case SCREEN_SD_ERROR: {
        int b = touch_bar_hit(x, y, 3);
        if (b == 0) {
            mount_and_scan();
            if (s_roms->count > 0 || s_sd_mounted) {
                s_screen = SCREEN_LIBRARY;
            } else {
                s_screen = SCREEN_SD_ERROR;
            }
            draw_current_screen();
        } else if (b == 1) {
            enter_portal();
        } else if (b == 2) {
            s_screen = SCREEN_HOME;
            draw_home_screen();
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
    case SCREEN_SETTINGS: {
        int b = touch_bar_hit(x, y, 5);
        if (b == 0) {
            s_settings_sel = (s_settings_sel + SETTINGS_ROW_COUNT - 1) %
                             SETTINGS_ROW_COUNT;
            draw_settings_screen();
            return;
        }
        if (b == 1) {
            s_settings_sel = (s_settings_sel + 1) % SETTINGS_ROW_COUNT;
            draw_settings_screen();
            return;
        }
        if (b == 2) {
            settings_adjust(-BRIGHTNESS_STEP);
            return;
        }
        if (b == 3) {
            settings_adjust(BRIGHTNESS_STEP);
            return;
        }
        if (b == 4) {
            s_screen = SCREEN_HOME;
            draw_home_screen();
            return;
        }
        int row = settings_row_at(y);
        if (row >= 0) {
            s_settings_sel = row;
            if (row == SETTINGS_ROW_WIFI) {
                open_wifi_screen();
                return;
            }
            if (row == SETTINGS_ROW_AUDIO) {
                settings_toggle_audio();
                return;
            }
            draw_settings_screen();
        }
        break;
    }
    case SCREEN_WIFI: {
        if (s_wifi_view == WIFI_VIEW_LIST) {
            int b = touch_bar_hit(x, y, 4);
            if (b == 0) {
                wifi_list_scan();
                return;
            }
            if (b == 1) {
                wifi_start_manual();
                return;
            }
            if (b == 2) {
                wifi_list_forget();
                return;
            }
            if (b == 3) {
                wifi_back_to_settings();
                return;
            }
            int idx = wifi_list_row_at(y);
            if (idx >= 0) {
                wifi_select_network(idx);
            }
        } else {
            int b = touch_bar_hit(x, y, 6);
            if (b == 0) {
                s_wifi_kbd_shift = !s_wifi_kbd_shift;
                draw_wifi_screen();
                return;
            }
            if (b == 1) {
                s_wifi_kbd_page = s_wifi_kbd_page == 0 ? 1 : 0;
                draw_wifi_screen();
                return;
            }
            if (b == 2) {
                wifi_kbd_delete();
                draw_wifi_screen();
                return;
            }
            if (b == 3) {
                wifi_edit_insert(' ');
                draw_wifi_screen();
                return;
            }
            if (b == 4) {
                wifi_kbd_submit();
                return;
            }
            if (b == 5) {
                s_wifi_view = WIFI_VIEW_LIST;
                s_wifi_msg[0] = '\0';
                draw_wifi_screen();
                return;
            }
            int krow = 0, kcol = 0;
            if (wifi_kbd_key_at(x, y, &krow, &kcol)) {
                wifi_kbd_activate(krow, kcol);
            }
        }
        break;
    }
    case SCREEN_GALLERY: {
        int b = touch_bar_hit(x, y, 5);
        if (b == 0) {
            if (s_gallery != NULL && s_gallery->count > 0) {
                s_gallery_sel = (s_gallery_sel + s_gallery->count - 1) %
                                s_gallery->count;
                draw_gallery_screen();
            }
            return;
        }
        if (b == 1) {
            if (s_gallery != NULL && s_gallery->count > 0) {
                s_gallery_sel = (s_gallery_sel + 1) % s_gallery->count;
                draw_gallery_screen();
            }
            return;
        }
        if (b == 2) {
            open_gallery_view();
            return;
        }
        if (b == 3) {
            s_screen = SCREEN_HOME;
            draw_home_screen();
            return;
        }
        if (b == 4) {
            gallery_rescan();
            return;
        }
        if (s_gallery != NULL && s_gallery->count > 0 &&
            y >= UI_LIST_TOP && y < content_bottom()) {
            int row = (y - UI_LIST_TOP) / menu_row_height();
            int rows = visible_rows();
            int idx = s_gallery_top + row;
            if (row >= 0 && row < rows && idx < s_gallery->count) {
                s_gallery_sel = idx;
                open_gallery_view();
            }
        }
        break;
    }
    case SCREEN_GALLERY_VIEW: {
        int b = touch_bar_hit(x, y, 3);
        if (b == 0) {
            gallery_move_view(-1);
        } else if (b == 1) {
            s_screen = SCREEN_GALLERY;
            draw_gallery_screen();
        } else if (b == 2) {
            gallery_move_view(1);
        }
        break;
    }
    case SCREEN_CORES: {
        int count = s_cores != NULL ? s_cores->count : 0;
        int b = touch_bar_hit(x, y, 6);
        if (b == 0) {
            if (count > 0) {
                s_core_sel = (s_core_sel + count - 1) % count;
            }
            s_core_msg[0] = '\0';
            draw_cores_screen();
            return;
        }
        if (b == 1) {
            if (count > 0) {
                s_core_sel = (s_core_sel + 1) % count;
            }
            s_core_msg[0] = '\0';
            draw_cores_screen();
            return;
        }
        if (b == 2) {
            if (count > 0) {
                open_core_detail(s_core_sel);
            }
            return;
        }
        if (b == 3) {
            delete_selected_core();
            return;
        }
        if (b == 4) {
            core_manager_sync();
            return;
        }
        if (b == 5) {
            s_core_msg[0] = '\0';
            s_screen = SCREEN_HOME;
            draw_home_screen();
            return;
        }
        if (count > 0 && y >= UI_LIST_TOP && y < content_bottom()) {
            int row = (y - UI_LIST_TOP) / menu_row_height();
            int rows = visible_rows();
            int idx = s_core_top + row;
            if (row >= 0 && row < rows && idx < count) {
                open_core_detail(idx);
            }
        }
        break;
    }
    case SCREEN_CORE_DETAIL: {
        bool interactive = !s_core_view.builtin;
        int b = touch_bar_hit(x, y, interactive ? 3 : 1);
        if (b < 0) {
            break;
        }
        if (!interactive) {
            s_screen = SCREEN_CORES;
            draw_cores_screen();
            return;
        }
        if (b == 0) {
            core_detail_primary_action();
        } else if (b == 1) {
            delete_view_core();
        } else if (b == 2) {
            s_screen = SCREEN_CORES;
            draw_cores_screen();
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
    if (s_roms == NULL) {
        s_roms = (rom_list_t *)heap_caps_calloc(
            1, sizeof(rom_list_t), MALLOC_CAP_8BIT);
    }
    if (s_roms == NULL) {
        ESP_LOGW(TAG, "PSRAM/internal alloc failed; using static ROM list");
        memset(&s_roms_fallback, 0, sizeof(s_roms_fallback));
        s_roms = &s_roms_fallback;
    }
    s_gallery = (screenshot_list_t *)heap_caps_calloc(
        1, sizeof(screenshot_list_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_gallery == NULL) {
        s_gallery = (screenshot_list_t *)heap_caps_calloc(
            1, sizeof(screenshot_list_t), MALLOC_CAP_8BIT);
    }
    if (s_gallery == NULL) {
        ESP_LOGW(TAG, "PSRAM/internal alloc failed; using static gallery list");
        memset(&s_gallery_fallback, 0, sizeof(s_gallery_fallback));
        s_gallery = &s_gallery_fallback;
    }
    s_cores = (core_list_t *)heap_caps_calloc(
        1, sizeof(core_list_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_cores == NULL) {
        s_cores = (core_list_t *)heap_caps_calloc(
            1, sizeof(core_list_t), MALLOC_CAP_8BIT);
    }
    if (s_cores == NULL) {
        ESP_LOGW(TAG, "no memory for core list; core manager disabled");
    }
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
        esp_err_t erase_err = nvs_flash_erase();
        if (erase_err != ESP_OK) {
            ESP_LOGW(TAG, "NVS erase failed: %s", esp_err_to_name(erase_err));
        } else {
            nvs_err = nvs_flash_init();
        }
    }
    if (nvs_err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(nvs_err));
    }
    load_brightness();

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
    esp_err_t spi_err = spi_bus_initialize(SPI2_HOST, &buscfg,
                                           SPI_DMA_CH_AUTO);
    if (spi_err != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %s (0x%x); restarting",
                 esp_err_to_name(spi_err), (unsigned)spi_err);
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    ESP_LOGI(TAG, "SPI bus ready: SCK=%d MOSI=%d MISO=%d",
             PIN_SPI_SCK, PIN_SPI_MOSI, PIN_SPI_MISO);

    ESP_LOGI(TAG, "initialising display CS=%d DC=%d RST=%d BL=%d",
             PIN_LCD_CS, PIN_LCD_DC, PIN_LCD_RST, PIN_LCD_BL);
    esp_err_t disp_err = display_init(&s_disp, SPI2_HOST, BOARD_LCD_DRIVER,
                                      PIN_LCD_CS, PIN_LCD_DC, PIN_LCD_RST,
                                      PIN_LCD_BL, LCD_SPI_HZ, LCD_BGR,
                                      LCD_INVERT);
    if (disp_err != ESP_OK) {
        ESP_LOGE(TAG, "display init failed: %s (0x%x); restarting",
                 esp_err_to_name(disp_err), (unsigned)disp_err);
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    st7735_set_rotation(&s_disp, LCD_ROTATION);
    st7735_set_backlight(&s_disp, s_brightness);

    buttons_init();
    ESP_LOGI(TAG, "buttons ready: UP=%d DOWN=%d LEFT=%d RIGHT=%d A=%d B=%d SEL=%d START=%d L=%d R=%d",
             PIN_BTN_UP, PIN_BTN_DOWN, PIN_BTN_LEFT, PIN_BTN_RIGHT,
             PIN_BTN_A, PIN_BTN_B, PIN_BTN_SELECT, PIN_BTN_START,
             PIN_BTN_L, PIN_BTN_R);
    touch_init();

    show_splash();

    (void)mount_and_scan();
    s_screen = SCREEN_HOME;
    draw_current_screen();
    TickType_t last_anim = xTaskGetTickCount();
    TickType_t last_sd_check = xTaskGetTickCount();
    while (1) {
        bool interacted = false;
        if (s_sd_mounted && s_screen != SCREEN_PORTAL &&
            (xTaskGetTickCount() - last_sd_check) >= pdMS_TO_TICKS(1000)) {
            last_sd_check = xTaskGetTickCount();
            if (!sd_card_check_alive()) {
                handle_sd_loss();
                interacted = true;
            }
        }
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
            case SCREEN_HOME:
                if (ev == BTN_UP) {
                    s_home_sel = (s_home_sel + HOME_ITEM_COUNT - 1) %
                                 HOME_ITEM_COUNT;
                    draw_home_screen();
                } else if (ev == BTN_DOWN) {
                    s_home_sel = (s_home_sel + 1) % HOME_ITEM_COUNT;
                    draw_home_screen();
                } else if (ev == BTN_A || ev == BTN_START) {
                    open_home_item(s_home_sel);
                }
                break;

            case SCREEN_LIBRARY:
                if (s_roms->count > 0 && ev == BTN_UP) {
                    s_selected = (s_selected + s_roms->count - 1) % s_roms->count;
                    draw_library_screen();
                } else if (s_roms->count > 0 && ev == BTN_DOWN) {
                    s_selected = (s_selected + 1) % s_roms->count;
                    draw_library_screen();
                } else if ((ev == BTN_A || ev == BTN_START) &&
                           s_roms->count > 0) {
                    s_screen = SCREEN_DETAIL;
                    draw_detail_screen();
                } else if (ev == BTN_B) {
                    s_screen = SCREEN_HOME;
                    draw_home_screen();
                } else if (ev == BTN_SELECT) {
                    menu_rescan();
                } else if (ev == BTN_L) {
                    enter_portal();
                }
                break;

            case SCREEN_DETAIL:
                if (ev == BTN_B) {
                    s_screen = SCREEN_LIBRARY;
                    draw_library_screen();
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
                        s_screen = SCREEN_LIBRARY;
                    } else {
                        s_screen = SCREEN_SD_ERROR;
                    }
                    draw_current_screen();
                } else if (ev == BTN_L) {
                    enter_portal();
                } else if (ev == BTN_B) {
                    s_screen = SCREEN_HOME;
                    draw_home_screen();
                }
                break;

            case SCREEN_PORTAL: {
                wifi_portal_status_t st;
                wifi_portal_get_status(&st);
                if (st.uploading) {
                    break;
                }
                if (ev == BTN_B || ev == BTN_SELECT) {
                    portal_exit();
                } else if (ev == BTN_A || ev == BTN_START) {
                    refresh_rom_list();
                    s_portal_cache_valid = false;
                }
                break;
            }

            case SCREEN_SETTINGS:
                if (ev == BTN_UP) {
                    s_settings_sel = (s_settings_sel + SETTINGS_ROW_COUNT - 1) %
                                     SETTINGS_ROW_COUNT;
                    draw_settings_screen();
                } else if (ev == BTN_DOWN) {
                    s_settings_sel = (s_settings_sel + 1) %
                                     SETTINGS_ROW_COUNT;
                    draw_settings_screen();
                } else if (ev == BTN_LEFT || ev == BTN_L) {
                    settings_adjust(-BRIGHTNESS_STEP);
                } else if (ev == BTN_RIGHT || ev == BTN_R) {
                    settings_adjust(BRIGHTNESS_STEP);
                } else if (ev == BTN_A || ev == BTN_START) {
                    if (s_settings_sel == SETTINGS_ROW_AUDIO) {
                        settings_toggle_audio();
                    } else if (s_settings_sel == SETTINGS_ROW_WIFI) {
                        open_wifi_screen();
                    }
                } else if (ev == BTN_B || ev == BTN_SELECT) {
                    s_screen = SCREEN_HOME;
                    draw_home_screen();
                }
                break;

            case SCREEN_WIFI:
                if (s_wifi_view == WIFI_VIEW_LIST) {
                    int count = s_wifi_scan.count;
                    if (ev == BTN_UP && count > 0) {
                        s_wifi_sel = (s_wifi_sel + count - 1) % count;
                        s_wifi_msg[0] = '\0';
                        draw_wifi_screen();
                    } else if (ev == BTN_DOWN && count > 0) {
                        s_wifi_sel = (s_wifi_sel + 1) % count;
                        s_wifi_msg[0] = '\0';
                        draw_wifi_screen();
                    } else if ((ev == BTN_A || ev == BTN_START) && count > 0) {
                        wifi_select_network(s_wifi_sel);
                    } else if (ev == BTN_SELECT || ev == BTN_R) {
                        wifi_list_scan();
                    } else if (ev == BTN_L) {
                        wifi_start_manual();
                    } else if (ev == BTN_B) {
                        wifi_back_to_settings();
                    }
                } else {
                    if (ev == BTN_UP) {
                        s_wifi_kbd_row = (s_wifi_kbd_row + WIFI_KBD_ROWS - 1) %
                                         WIFI_KBD_ROWS;
                        draw_wifi_screen();
                    } else if (ev == BTN_DOWN) {
                        s_wifi_kbd_row = (s_wifi_kbd_row + 1) % WIFI_KBD_ROWS;
                        draw_wifi_screen();
                    } else if (ev == BTN_LEFT) {
                        s_wifi_kbd_col = (s_wifi_kbd_col + WIFI_KBD_COLS - 1) %
                                         WIFI_KBD_COLS;
                        draw_wifi_screen();
                    } else if (ev == BTN_RIGHT) {
                        s_wifi_kbd_col = (s_wifi_kbd_col + 1) % WIFI_KBD_COLS;
                        draw_wifi_screen();
                    } else if (ev == BTN_A || ev == BTN_START) {
                        wifi_kbd_activate(s_wifi_kbd_row, s_wifi_kbd_col);
                    } else if (ev == BTN_SELECT || ev == BTN_L) {
                        wifi_kbd_delete();
                        draw_wifi_screen();
                    } else if (ev == BTN_R) {
                        s_wifi_kbd_shift = !s_wifi_kbd_shift;
                        draw_wifi_screen();
                    } else if (ev == BTN_B) {
                        s_wifi_view = WIFI_VIEW_LIST;
                        s_wifi_msg[0] = '\0';
                        draw_wifi_screen();
                    }
                }
                break;

            case SCREEN_GALLERY:
                if (ev == BTN_UP) {
                    if (s_gallery != NULL && s_gallery->count > 0) {
                        s_gallery_sel = (s_gallery_sel + s_gallery->count - 1) %
                                        s_gallery->count;
                    }
                    draw_gallery_screen();
                } else if (ev == BTN_DOWN) {
                    if (s_gallery != NULL && s_gallery->count > 0) {
                        s_gallery_sel = (s_gallery_sel + 1) %
                                        s_gallery->count;
                    }
                    draw_gallery_screen();
                } else if (ev == BTN_A || ev == BTN_START) {
                    open_gallery_view();
                } else if (ev == BTN_SELECT) {
                    gallery_rescan();
                } else if (ev == BTN_B) {
                    s_screen = SCREEN_HOME;
                    draw_home_screen();
                }
                break;

            case SCREEN_GALLERY_VIEW:
                if (ev == BTN_LEFT || ev == BTN_L) {
                    gallery_move_view(-1);
                } else if (ev == BTN_RIGHT || ev == BTN_R) {
                    gallery_move_view(1);
                } else if (ev == BTN_B || ev == BTN_SELECT) {
                    s_screen = SCREEN_GALLERY;
                    draw_gallery_screen();
                }
                break;

            case SCREEN_CORES: {
                int count = s_cores != NULL ? s_cores->count : 0;
                if (ev == BTN_UP && count > 0) {
                    s_core_sel = (s_core_sel + count - 1) % count;
                    s_core_msg[0] = '\0';
                    draw_cores_screen();
                } else if (ev == BTN_DOWN && count > 0) {
                    s_core_sel = (s_core_sel + 1) % count;
                    s_core_msg[0] = '\0';
                    draw_cores_screen();
                } else if ((ev == BTN_A || ev == BTN_START) && count > 0) {
                    open_core_detail(s_core_sel);
                } else if (ev == BTN_B) {
                    s_core_msg[0] = '\0';
                    s_screen = SCREEN_HOME;
                    draw_home_screen();
                } else if (ev == BTN_SELECT) {
                    core_manager_sync();
                } else if (ev == BTN_L) {
                    delete_selected_core();
                }
                break;
            }

            case SCREEN_CORE_DETAIL:
                if (ev == BTN_B) {
                    s_screen = SCREEN_CORES;
                    draw_cores_screen();
                } else if (ev == BTN_A || ev == BTN_START) {
                    core_detail_primary_action();
                } else if (ev == BTN_SELECT || ev == BTN_L) {
                    delete_view_core();
                }
                break;

            default:
                break;
            }
        }
        if (interacted) {
            last_anim = xTaskGetTickCount();
        } else if ((s_screen == SCREEN_LIBRARY || s_screen == SCREEN_DETAIL ||
                    s_screen == SCREEN_SD_ERROR ||
                    s_screen == SCREEN_CORES) &&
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
