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

static int visible_rows(void)
{
    int rows = (s_disp.height - 44) / 14 + 1;
    if (rows < 3) {
        rows = 3;
    }
    if (rows > 10) {
        rows = 10;
    }
    return rows;
}

static int text_cols(void)
{
    int cols = (s_disp.width - 12) / 6;
    if (cols < 10) {
        cols = 10;
    }
    return cols;
}

static void draw_header(const char *title, const char *right)
{
    st7735_fill_rect(&s_disp, 0, 0, s_disp.width, 15, ST_BLUE);
    st7735_draw_text(&s_disp, 4, 4, title, ST_WHITE, ST_BLUE, 1);
    if (right != NULL) {
        int len = (int)strlen(right);
        int x = (int)s_disp.width - 4 - len * 6;
        if (x > (int)strlen(title) * 6 + 12) {
            st7735_draw_text(&s_disp, x, 4, right, ST_WHITE, ST_BLUE, 1);
        }
    }
}

static void draw_footer(const char *text)
{
    st7735_fill_rect(&s_disp, 0, s_disp.height - 14, s_disp.width, 14, ST_DARK);
    st7735_draw_text(&s_disp, 4, s_disp.height - 11, text,
                     ST_WHITE, ST_DARK, 1);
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
                              const char *text, uint16_t fg)
{
    int len = (int)strlen(text);
    int pos = 0;
    int max_y = (int)s_disp.height - 16;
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
        st7735_draw_text(&s_disp, x, y, line, fg, ST_BLACK, 1);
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
    st7735_fill(&s_disp, ST_BLACK);

    char counter[24] = "";
    if (s_roms->count > 0) {
        snprintf(counter, sizeof(counter), "%d/%d", s_selected + 1, s_roms->count);
    }
    draw_header("GBA ROMS", counter);

    if (s_roms->count == 0) {
        st7735_draw_text(&s_disp, 4, 24, "No .gba ROMs found", ST_YELLOW, ST_BLACK, 1);
        st7735_draw_text(&s_disp, 4, 42, "Copy ROMs to:", ST_WHITE, ST_BLACK, 1);
        st7735_draw_text(&s_disp, 4, 54, "/sdcard/roms/", ST_CYAN, ST_BLACK, 1);
        st7735_draw_text(&s_disp, 4, 72, "or press L to upload", ST_GREEN, ST_BLACK, 1);
        st7735_draw_text(&s_disp, 4, 84, "over WiFi from your", ST_WHITE, ST_BLACK, 1);
        st7735_draw_text(&s_disp, 4, 96, "phone or computer.", ST_WHITE, ST_BLACK, 1);
        if (s_roms->total_gba > s_roms->count) {
            char msg[32];
            snprintf(msg, sizeof(msg), "Showing first %d ROMs", MAX_ROMS);
            st7735_draw_text(&s_disp, 4, 108, msg, ST_RED, ST_BLACK, 1);
        }
    } else {
        ensure_selected_visible();
        int rows = visible_rows();
        int label_chars = text_cols();
        if (label_chars > 50) {
            label_chars = 50;
        }
        for (int row = 0; row < rows; row++) {
            int idx = s_top + row;
            if (idx >= s_roms->count) {
                break;
            }
            int y = 20 + row * 14;
            bool hi = (idx == s_selected);
            uint16_t bg = hi ? ST_BLUE : ST_BLACK;
            if (hi) {
                st7735_fill_rect(&s_disp, 2, y - 2, s_disp.width - 4, 12, ST_BLUE);
            }
            char label[64];
            rom_display_name(s_roms->items[idx].name, label,
                             (size_t)label_chars + 1);
            st7735_draw_text(&s_disp, 6, y, label, ST_WHITE, bg, 1);
        }
    }

    draw_footer("UP/DN A:OPEN L:WIFI");
    st7735_flush(&s_disp);
}

static void draw_detail_screen(void)
{
    st7735_fill(&s_disp, ST_BLACK);
    draw_header("ROM INFO", NULL);

    if (s_roms->count == 0) {
        st7735_draw_text(&s_disp, 4, 30, "No ROM selected", ST_RED, ST_BLACK, 1);
        draw_footer("B: BACK");
        st7735_flush(&s_disp);
        return;
    }

    const rom_entry_t *rom = &s_roms->items[s_selected];
    st7735_draw_text(&s_disp, 6, 22, "File:", ST_GRAY, ST_BLACK, 1);

    // Filename on up to two 24-character lines.
    char line1[25], line2[25];
    size_t n = strlen(rom->name);
    size_t take = n > 24 ? 24 : n;
    memcpy(line1, rom->name, take);
    line1[take] = '\0';
    if (n > 24) {
        size_t rest = n - 24;
        if (rest > 24) {
            rest = 24;
        }
        memcpy(line2, rom->name + 24, rest);
        line2[rest] = '\0';
    } else {
        line2[0] = '\0';
    }
    st7735_draw_text(&s_disp, 6, 34, line1, ST_WHITE, ST_BLACK, 1);
    if (line2[0]) {
        st7735_draw_text(&s_disp, 6, 46, line2, ST_WHITE, ST_BLACK, 1);
    }

    char size_line[40];
    snprintf(size_line, sizeof(size_line), "Size: %lu KB",
             (unsigned long)((rom->size + 1023u) / 1024u));
    st7735_draw_text(&s_disp, 6, 64, size_line, ST_CYAN, ST_BLACK, 1);

    if (rom->from_flash) {
        st7735_draw_text(&s_disp, 6, 82, "Stored: internal flash",
                         ST_YELLOW, ST_BLACK, 1);
    } else {
        st7735_draw_text(&s_disp, 6, 82, "Stored: microSD card",
                         ST_YELLOW, ST_BLACK, 1);
    }
    st7735_draw_text(&s_disp, 6, 94, "First run packs to flash.",
                     ST_YELLOW, ST_BLACK, 1);

    draw_footer("B: BACK  A: PLAY");
    st7735_flush(&s_disp);
}

static void draw_progress_screen(const char *label, int pct)
{
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    st7735_fill(&s_disp, ST_BLACK);
    draw_header("LOADING ROM", NULL);

    if (s_roms->count > 0) {
        char title[25];
        rom_display_name(s_roms->items[s_selected].name, title, sizeof(title));
        st7735_draw_text(&s_disp, 4, 20, title, ST_CYAN, ST_BLACK, 1);
    }

    st7735_draw_text(&s_disp, 4, 40, label != NULL ? label : "Working...",
                     ST_WHITE, ST_BLACK, 1);

    const int bar_x = 4, bar_y = 58, bar_h = 10;
    const int bar_w = s_disp.width - 8;
    st7735_fill_rect(&s_disp, bar_x, bar_y, bar_w, bar_h, ST_DARK);
    int fill = (bar_w * pct) / 100;
    if (fill > 0) {
        st7735_fill_rect(&s_disp, bar_x, bar_y, fill, bar_h, ST_GREEN);
    }

    char pct_buf[8];
    snprintf(pct_buf, sizeof(pct_buf), "%d%%", pct);
    st7735_draw_text(&s_disp, 4, 76, pct_buf, ST_WHITE, ST_BLACK, 1);

    draw_footer("PLEASE WAIT");
    st7735_flush(&s_disp);
}

static void launch_progress_cb(const char *label, int pct, void *ctx)
{
    (void)ctx;
    draw_progress_screen(label, pct);
}

static void draw_launch_screen(void)
{
    st7735_fill(&s_disp, ST_BLACK);
    draw_header("LAUNCH FAILED", NULL);

    if (s_roms->count > 0) {
        char title[25];
        rom_display_name(s_roms->items[s_selected].name, title, sizeof(title));
        st7735_draw_text(&s_disp, 4, 20, title, ST_CYAN, ST_BLACK, 1);
    }

    draw_wrapped_text(4, 38, text_cols(),
                      s_launch_err[0] ? s_launch_err : "Unknown error",
                      ST_RED);
    draw_footer("A/B: BACK TO ROM INFO");
    st7735_flush(&s_disp);
}

static void draw_sd_error_screen(void)
{
    st7735_fill(&s_disp, ST_BLACK);
    draw_header("SD CARD ERROR", NULL);

    char line[48];
    snprintf(line, sizeof(line), "mount err 0x%x", (unsigned)s_sd_err);
    st7735_draw_text(&s_disp, 4, 22, line, ST_RED, ST_BLACK, 1);
    st7735_draw_text(&s_disp, 4, 34, esp_err_to_name(s_sd_err),
                     ST_WHITE, ST_BLACK, 1);
    st7735_draw_text(&s_disp, 4, 50, "Check wiring:", ST_YELLOW, ST_BLACK, 1);
    snprintf(line, sizeof(line), "MISO=%d  CS=%d", PIN_SPI_MISO, PIN_SD_CS);
    st7735_draw_text(&s_disp, 4, 62, line, ST_WHITE, ST_BLACK, 1);
    st7735_draw_text(&s_disp, 4, 76, "5V VCC, common GND", ST_WHITE, ST_BLACK, 1);
    st7735_draw_text(&s_disp, 4, 88, "and reseat microSD", ST_WHITE, ST_BLACK, 1);
    st7735_draw_text(&s_disp, 4, 100, "L: WiFi upload", ST_GREEN, ST_BLACK, 1);
    draw_footer("A:RETRY  L:WIFI");
    st7735_flush(&s_disp);
}

static void draw_portal_screen(const wifi_portal_status_t *st)
{
    st7735_fill(&s_disp, ST_BLACK);
    draw_header("WIFI ROM UPLOAD", "AP");

    char line[80];
    int cols = text_cols();
    if (st->sta) {
        snprintf(line, sizeof(line), "WiFi: %.30s", st->ssid);
        st7735_draw_text(&s_disp, 4, 18, line, ST_WHITE, ST_BLACK, 1);
        st7735_draw_text(&s_disp, 4, 29, "Joined local network",
                         ST_GRAY, ST_BLACK, 1);
    } else {
        snprintf(line, sizeof(line), "AP: %.30s", st->ssid);
        st7735_draw_text(&s_disp, 4, 18, line, ST_WHITE, ST_BLACK, 1);
        if (st->password[0]) {
            snprintf(line, sizeof(line), "PW: %.30s", st->password);
        } else {
            snprintf(line, sizeof(line), "PW: (open)");
        }
        st7735_draw_text(&s_disp, 4, 29, line, ST_WHITE, ST_BLACK, 1);
    }
    snprintf(line, sizeof(line), "http://%s/", st->ip);
    st7735_draw_text(&s_disp, 4, 40, line, ST_CYAN, ST_BLACK, 1);
    snprintf(line, sizeof(line), "Store: %s",
             st->sd_present ? "microSD card" : "internal flash");
    st7735_draw_text(&s_disp, 4, 51, line, ST_YELLOW, ST_BLACK, 1);

    if (st->uploading) {
        char fname[64];
        size_t n = strlen(st->filename);
        if (n > (size_t)cols) {
            n = (size_t)cols;
        }
        memcpy(fname, st->filename, n);
        fname[n] = '\0';
        st7735_draw_text(&s_disp, 4, 64, fname, ST_WHITE, ST_BLACK, 1);

        const int bar_x = 4, bar_y = 77, bar_h = 9;
        const int bar_w = s_disp.width - 8;
        st7735_fill_rect(&s_disp, bar_x, bar_y, bar_w, bar_h, ST_DARK);
        int pct = st->pct;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        int fill = (bar_w * pct) / 100;
        if (fill > 0) {
            st7735_fill_rect(&s_disp, bar_x, bar_y, fill, bar_h, ST_GREEN);
        }
        char pbuf[32];
        snprintf(pbuf, sizeof(pbuf), "%d%%", pct);
        st7735_draw_text(&s_disp, 4, 91, pbuf, ST_GREEN, ST_BLACK, 1);
        draw_footer("UPLOADING - PLEASE WAIT");
    } else {
        const char *msg = st->last_message[0] ? st->last_message
                                              : "Open the URL on your phone";
        uint16_t color = st->last_ok ? ST_WHITE : ST_RED;
        draw_wrapped_text(4, 64, cols, msg, color);
        draw_footer("B: EXIT  A: RESCAN");
    }
    st7735_flush(&s_disp);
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
    st7735_fill(&s_disp, ST_BLACK);
    draw_header("ESP32-S3 RETRO", NULL);
    st7735_draw_text(&s_disp, 4, 34, "Retro handheld", ST_WHITE, ST_BLACK, 1);
    st7735_draw_text(&s_disp, 4, 50, "Starting...", ST_GRAY, ST_BLACK, 1);
    st7735_draw_text(&s_disp, 4, 68, "Mounting microSD...", ST_CYAN, ST_BLACK, 1);
    st7735_flush(&s_disp);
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

static void handle_touch(int x, int y)
{
    (void)x;
    switch (s_screen) {
    case SCREEN_MENU:
        if (s_roms->count > 0 && y >= 18) {
            int row = (y - 18) / 14;
            int rows = visible_rows();
            int idx = s_top + row;
            if (row >= 0 && row < rows && idx < s_roms->count) {
                s_selected = idx;
                s_screen = SCREEN_DETAIL;
                draw_detail_screen();
            }
        }
        break;
    case SCREEN_DETAIL:
        if (s_roms->count > 0) {
            if (y >= (int)s_disp.height / 2) {
                launch_selected_rom();
            } else {
                s_screen = SCREEN_MENU;
                draw_menu_screen();
            }
        }
        break;
    case SCREEN_LAUNCH:
        s_screen = SCREEN_DETAIL;
        draw_detail_screen();
        break;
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

    while (1) {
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

        if (touch_available() && s_screen != SCREEN_PORTAL &&
            s_screen != SCREEN_SD_ERROR) {
            int tx = 0, ty = 0;
            bool touched = touch_poll(&tx, &ty, s_disp.width, s_disp.height);
            if (touched && !s_touch_down) {
                s_touch_down = true;
                handle_touch(tx, ty);
            } else if (!touched) {
                s_touch_down = false;
            }
        }

        button_id_t ev = buttons_scan();
        if (ev != BTN_COUNT) {
            ESP_LOGI(TAG, "button: %s", button_name(ev));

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
                    if (s_sd_mounted) {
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
                if (ev == BTN_B || ev == BTN_SELECT) {
                    if (!st.uploading) {
                        wifi_portal_stop();
                        s_portal_cache_valid = false;
                        refresh_rom_list();
                        s_screen = SCREEN_MENU;
                        draw_current_screen();
                    }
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
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}
