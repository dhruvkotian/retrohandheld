#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#include "driver/spi_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Display controllers supported by the generalized SPI TFT driver. */
typedef enum {
    DISPLAY_CTRL_ST7735 = 1,
    DISPLAY_CTRL_ST7796S = 2,
} display_ctrl_t;

typedef struct {
    spi_device_handle_t spi;
    int cs;
    int dc;
    int rst;
    int bl;
    /* Logical UI dimensions (what menu/layout code sees). On a 480x320 panel
     * this is 240x160 with ui_scale=2; on the 160x128 ST7735 it is 160x128
     * with ui_scale=1. */
    uint16_t width;
    uint16_t height;
    /* Physical panel dimensions in the current rotation. */
    uint16_t panel_width;
    uint16_t panel_height;
    uint8_t ui_scale;
    uint8_t controller;
    uint16_t *fb;          // physical RGB565 framebuffer in wire (BE) order
    size_t fb_pixels;
    uint8_t rotation;
    bool bgr;
    bool invert;
    bool fb_external;      // framebuffer lives in PSRAM
    uint8_t *tx_stage;     // internal DMA bounce buffer for PSRAM fb
    size_t tx_stage_size;
    bool clip_on;          // optional logical row clip for partial redraws
    int clip_y0;
    int clip_y1;
    bool bl_pwm;           // backlight driven by LEDC PWM
    int bl_brightness;     // current backlight percent (0-100)
} st7735_t;

/* Legacy initializer: original ST7735 160x128 panel. */
esp_err_t st7735_init(st7735_t *d, spi_host_device_t host,
                      int cs, int dc, int rst, uint32_t clock_hz, bool bgr);

/* Generalized initializer used by the board profile. */
esp_err_t display_init(st7735_t *d, spi_host_device_t host, uint8_t controller,
                       int cs, int dc, int rst, int bl,
                       uint32_t clock_hz, bool bgr, bool invert);

void st7735_set_rotation(st7735_t *d, uint8_t rotation);

/* Backlight brightness, 0-100%. No-op when the board has no backlight pin.
 * Uses LEDC PWM when available, otherwise switches the pin on/off. */
void st7735_set_backlight(st7735_t *d, int percent);

/* Draw a host-order RGB565 image scaled nearest-neighbour into a logical
 * rectangle (x, y, w, h). */
void st7735_draw_rgb565_image(st7735_t *d, int x, int y, int w, int h,
                              const uint16_t *src, int src_w, int src_h);

void st7735_set_clip_rows(st7735_t *d, int y0, int y1);
void st7735_clear_clip(st7735_t *d);

void st7735_fill(st7735_t *d, uint16_t color);
void st7735_fill_rect(st7735_t *d, int x, int y, int w, int h, uint16_t color);
void st7735_draw_char(st7735_t *d, int x, int y, char ch,
                      uint16_t fg, uint16_t bg, int scale);
void st7735_draw_text(st7735_t *d, int x, int y, const char *text,
                      uint16_t fg, uint16_t bg, int scale);
/* Draw text/rect while keeping the existing pixels visible around/through. */
void st7735_draw_text_trans(st7735_t *d, int x, int y, const char *text,
                            uint16_t fg, int scale);
void st7735_blend_rect(st7735_t *d, int x, int y, int w, int h,
                       uint16_t color, uint8_t alpha);
void st7735_flush(st7735_t *d);

// Flush a horizontal band of full-width physical rows starting at y.
void st7735_flush_rows(st7735_t *d, int y, int rows);
void st7735_flush_rows_async(st7735_t *d, int y, int rows);
/* Flush rows*panel_width pixels from an arbitrary contiguous band buffer,
 * placing them at panel rows y..y+rows-1. Used for double-buffered game
 * frames on the 160x128 direct path. */
void st7735_flush_band_async(st7735_t *d, const uint16_t *pixels,
                             int y, int rows);
void st7735_flush_wait(void);

// Recursive lock shared with SD/save/fat transactions so an SD transaction can
// never interleave with a multi-chunk LCD flush on the shared SPI bus.
void st7735_bus_lock(void);
void st7735_bus_unlock(void);

#define RGB565(r, g, b) \
    ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

#define ST_BLACK   0x0000
#define ST_WHITE   0xFFFF
#define ST_RED     0xF800
#define ST_GREEN   0x07E0
#define ST_BLUE    0x001F
#define ST_YELLOW  0xFFE0
#define ST_CYAN    0x07FF
#define ST_MAGENTA 0xF81F
#define ST_ORANGE  0xFD20
#define ST_GRAY    0x8410
#define ST_DARK    0x1082

#ifdef __cplusplus
}
#endif
