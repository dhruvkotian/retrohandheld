#include "st7735.h"
#include "font5x7.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "display";
static SemaphoreHandle_t s_bus_lock;
static inline void cs_low(st7735_t *d);
static inline void cs_high(st7735_t *d);

/* Asynchronous row flush state. The SPI DMA engine keeps transmitting the
 * previous frame while the core-1 renderer starts the next one, so the wire
 * time overlaps rendering instead of blocking it. Any synchronous bus user
 * first completes the pending transfer under the bus lock (which also protects
 * the shared SPI2/SD bus). */
static bool s_async_active;
static st7735_t *s_async_dev;
static int s_async_count;
static spi_transaction_t s_async_tx[4];

static void st7735_async_finish_locked(void)
{
    if (!s_async_active || s_async_dev == NULL) {
        s_async_active = false;
        s_async_count = 0;
        s_async_dev = NULL;
        return;
    }
    st7735_t *dev = s_async_dev;
    for (int i = 0; i < s_async_count; i++) {
        spi_transaction_t *done = NULL;
        esp_err_t err = spi_device_get_trans_result(dev->spi, &done,
                                                     portMAX_DELAY);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "async SPI wait failed: %s", esp_err_to_name(err));
        }
    }
    cs_high(dev);
    s_async_active = false;
    s_async_count = 0;
    s_async_dev = NULL;
}

void st7735_bus_lock(void)
{
    if (s_bus_lock == NULL) {
        s_bus_lock = xSemaphoreCreateRecursiveMutex();
    }
    if (s_bus_lock != NULL) {
        xSemaphoreTakeRecursive(s_bus_lock, portMAX_DELAY);
    }
    st7735_async_finish_locked();
}

void st7735_bus_unlock(void)
{
    if (s_bus_lock != NULL) {
        xSemaphoreGiveRecursive(s_bus_lock);
    }
}

// Common MIPI-ish commands
#define CMD_SWRESET 0x01
#define CMD_SLPOUT  0x11
#define CMD_INVOFF  0x20
#define CMD_INVON   0x21
#define CMD_DISPOFF 0x28
#define CMD_DISPON  0x29
#define CMD_CASET   0x2A
#define CMD_RASET   0x2B
#define CMD_RAMWR   0x2C
#define CMD_MADCTL  0x36
#define CMD_COLMOD  0x3A
#define CMD_NORON   0x13

// ST7735-specific
#define CMD_FRMCTR1 0xB1
#define CMD_FRMCTR2 0xB2
#define CMD_FRMCTR3 0xB3
#define CMD_INVCTR  0xB4
#define CMD_PWCTR1  0xC0
#define CMD_PWCTR2  0xC1
#define CMD_PWCTR3  0xC2
#define CMD_PWCTR4  0xC3
#define CMD_PWCTR5  0xC4
#define CMD_VMCTR1  0xC5
#define CMD_GMCTRP1 0xE0
#define CMD_GMCTRN1 0xE1

static inline uint16_t bswap16(uint16_t v)
{
    return (uint16_t)((v >> 8) | (v << 8));
}

static inline void cs_low(st7735_t *d)  { gpio_set_level(d->cs, 0); }
static inline void cs_high(st7735_t *d) { gpio_set_level(d->cs, 1); }
static inline void dc_cmd(st7735_t *d)  { gpio_set_level(d->dc, 0); }
static inline void dc_data(st7735_t *d) { gpio_set_level(d->dc, 1); }

static bool bl_active_high(void)
{
#if defined(CONFIG_BOARD_LCD_BL_ACTIVE_HIGH) && CONFIG_BOARD_LCD_BL_ACTIVE_HIGH
    return true;
#else
    return false;
#endif
}

static int bl_on_level(void)
{
    return bl_active_high() ? 1 : 0;
}

#define BL_PWM_MODE      LEDC_LOW_SPEED_MODE
#define BL_PWM_TIMER     LEDC_TIMER_0
#define BL_PWM_CHANNEL   LEDC_CHANNEL_0
#define BL_PWM_FREQ_HZ   5000
#define BL_PWM_RES       LEDC_TIMER_10_BIT
#define BL_PWM_MAX       1023u

static bool backlight_init_pin(st7735_t *d)
{
    if (d->bl < 0) {
        return false;
    }
    /* Use full drive strength: some 4-inch modules have a transistor or LED
     * load on BL_EN, and the default drive can sag on long jumpers. */
    (void)gpio_set_drive_capability((gpio_num_t)d->bl, GPIO_DRIVE_CAP_3);

    ledc_timer_config_t timer = {
        .speed_mode = BL_PWM_MODE,
        .duty_resolution = BL_PWM_RES,
        .timer_num = BL_PWM_TIMER,
        .freq_hz = BL_PWM_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    if (ledc_timer_config(&timer) == ESP_OK) {
        ledc_channel_config_t channel = {
            .gpio_num = d->bl,
            .speed_mode = BL_PWM_MODE,
            .channel = BL_PWM_CHANNEL,
            .intr_type = LEDC_INTR_DISABLE,
            .timer_sel = BL_PWM_TIMER,
            .duty = BL_PWM_MAX,
            .hpoint = 0,
            .flags.output_invert = !bl_active_high(),
        };
        if (ledc_channel_config(&channel) == ESP_OK) {
            return true;
        }
        ESP_LOGW(TAG, "backlight PWM init failed; using on/off GPIO");
    } else {
        ESP_LOGW(TAG, "backlight PWM timer failed; using on/off GPIO");
    }

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << d->bl,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    (void)gpio_config(&io);
    gpio_set_level(d->bl, bl_on_level());
    return false;
}

void st7735_set_backlight(st7735_t *d, int percent)
{
    if (d == NULL || d->bl < 0) {
        return;
    }
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }
    d->bl_brightness = percent;
    if (d->bl_pwm) {
        uint32_t duty = ((uint32_t)percent * BL_PWM_MAX + 50u) / 100u;
        (void)ledc_set_duty(BL_PWM_MODE, BL_PWM_CHANNEL, duty);
        (void)ledc_update_duty(BL_PWM_MODE, BL_PWM_CHANNEL);
    } else {
        int on = bl_on_level();
        gpio_set_level(d->bl, percent > 0 ? on : !on);
    }
}

// Small transfers (commands/arguments, <=4 bytes per transaction).
// Uses SPI_TRANS_USE_TXDATA so stack buffers are safe with DMA enabled.
// Returns an error instead of aborting on a transient/broken SPI transfer.
static esp_err_t spi_tx_short(st7735_t *d, const uint8_t *data, size_t len)
{
    if (d == NULL || d->spi == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t off = 0;
    while (off < len) {
        size_t n = len - off;
        if (n > 4) {
            n = 4;
        }
        spi_transaction_t t = {0};
        t.flags = SPI_TRANS_USE_TXDATA;
        t.length = n * 8;
        memcpy(t.tx_data, data + off, n);
        esp_err_t err = spi_device_polling_transmit(d->spi, &t);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SPI short tx failed: %s", esp_err_to_name(err));
            return err;
        }
        off += n;
    }
    return ESP_OK;
}

// Large transfers must come from DMA-capable internal RAM.
static esp_err_t spi_tx_dma(st7735_t *d, const void *data, size_t len)
{
    if (d == NULL || d->spi == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    spi_transaction_t t = {0};
    t.length = len * 8;
    t.tx_buffer = data;
    esp_err_t err = spi_device_polling_transmit(d->spi, &t);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI DMA tx failed: %s", esp_err_to_name(err));
    }
    return err;
}

static void write_cmd(st7735_t *d, uint8_t cmd, const uint8_t *data, size_t len)
{
    cs_low(d);
    dc_cmd(d);
    spi_tx_short(d, &cmd, 1);
    if (len > 0) {
        dc_data(d);
        spi_tx_short(d, data, len);
    }
    cs_high(d);
}

static void set_window(st7735_t *d, int x0, int y0, int x1, int y1)
{
    uint8_t caset[4] = {
        (uint8_t)(x0 >> 8), (uint8_t)(x0 & 0xFF),
        (uint8_t)(x1 >> 8), (uint8_t)(x1 & 0xFF),
    };
    uint8_t raset[4] = {
        (uint8_t)(y0 >> 8), (uint8_t)(y0 & 0xFF),
        (uint8_t)(y1 >> 8), (uint8_t)(y1 & 0xFF),
    };
    write_cmd(d, CMD_CASET, caset, sizeof(caset));
    write_cmd(d, CMD_RASET, raset, sizeof(raset));
    write_cmd(d, CMD_RAMWR, NULL, 0);
}

static esp_err_t init_st7735_panel(st7735_t *d)
{
    static const uint8_t frmctr1[] = {0x01, 0x2C, 0x2D};
    static const uint8_t frmctr2[] = {0x01, 0x2C, 0x2D};
    static const uint8_t frmctr3[] = {0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D};
    static const uint8_t invctr[]  = {0x07};
    static const uint8_t pwctr1[]  = {0xA2, 0x02, 0x84};
    static const uint8_t pwctr2[]  = {0xC5};
    static const uint8_t pwctr3[]  = {0x0A, 0x00};
    static const uint8_t pwctr4[]  = {0x8A, 0x2A};
    static const uint8_t pwctr5[]  = {0x8A, 0xEE};
    static const uint8_t vmctr1[]  = {0x0E};
    static const uint8_t colmod[]  = {0x05}; // 16-bit RGB565
    static const uint8_t gmctrp1[] = {
        0x02, 0x1C, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2D,
        0x29, 0x25, 0x2B, 0x39, 0x00, 0x01, 0x03, 0x10,
    };
    static const uint8_t gmctrn1[] = {
        0x03, 0x1D, 0x07, 0x06, 0x2E, 0x2C, 0x29, 0x2D,
        0x2E, 0x2E, 0x37, 0x3F, 0x00, 0x00, 0x02, 0x10,
    };

    write_cmd(d, CMD_SWRESET, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(150));
    write_cmd(d, CMD_SLPOUT, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(120));

    write_cmd(d, CMD_FRMCTR1, frmctr1, sizeof(frmctr1));
    write_cmd(d, CMD_FRMCTR2, frmctr2, sizeof(frmctr2));
    write_cmd(d, CMD_FRMCTR3, frmctr3, sizeof(frmctr3));
    write_cmd(d, CMD_INVCTR,  invctr,  sizeof(invctr));
    write_cmd(d, CMD_PWCTR1,  pwctr1,  sizeof(pwctr1));
    write_cmd(d, CMD_PWCTR2,  pwctr2,  sizeof(pwctr2));
    write_cmd(d, CMD_PWCTR3,  pwctr3,  sizeof(pwctr3));
    write_cmd(d, CMD_PWCTR4,  pwctr4,  sizeof(pwctr4));
    write_cmd(d, CMD_PWCTR5,  pwctr5,  sizeof(pwctr5));
    write_cmd(d, CMD_VMCTR1,  vmctr1,  sizeof(vmctr1));
    write_cmd(d, d->invert ? CMD_INVON : CMD_INVOFF, NULL, 0);
    write_cmd(d, CMD_COLMOD,  colmod,  sizeof(colmod));
    write_cmd(d, CMD_GMCTRP1, gmctrp1, sizeof(gmctrp1));
    write_cmd(d, CMD_GMCTRN1, gmctrn1, sizeof(gmctrn1));
    write_cmd(d, CMD_NORON,   NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    write_cmd(d, CMD_DISPON,  NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    return ESP_OK;
}

static esp_err_t init_st7796s_panel(st7735_t *d)
{
    static const uint8_t c0[] = {0x80, 0x45};
    static const uint8_t c1[] = {0x13};
    static const uint8_t c2[] = {0xA7};
    static const uint8_t c5[] = {0x0A};
    static const uint8_t e8[] = {
        0x40, 0x8A, 0x00, 0x00, 0x29, 0x19, 0xA5, 0x33,
    };
    static const uint8_t gmmp[] = {
        0xF0, 0x09, 0x0B, 0x06, 0x04, 0x15, 0x2F, 0x54,
        0x42, 0x3C, 0x17, 0x14, 0x18, 0x1B,
    };
    static const uint8_t gmmn[] = {
        0xE0, 0x09, 0x0B, 0x06, 0x04, 0x03, 0x2B, 0x43,
        0x42, 0x3C, 0x16, 0x14, 0x18, 0x1B,
    };
    static const uint8_t colmod[] = {0x55}; // 16-bit RGB565

    write_cmd(d, CMD_SWRESET, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(150));
    write_cmd(d, 0xF0, (const uint8_t[]){0xC3}, 1);
    write_cmd(d, 0xF0, (const uint8_t[]){0x96}, 1);
    write_cmd(d, CMD_COLMOD, colmod, sizeof(colmod));
    write_cmd(d, 0xB4, (const uint8_t[]){0x01}, 1);
    write_cmd(d, 0xB7, (const uint8_t[]){0xC6}, 1);
    write_cmd(d, 0xC0, c0, sizeof(c0));
    write_cmd(d, 0xC1, c1, sizeof(c1));
    write_cmd(d, 0xC2, c2, sizeof(c2));
    write_cmd(d, 0xC5, c5, sizeof(c5));
    write_cmd(d, 0xE8, e8, sizeof(e8));
    write_cmd(d, 0xE0, gmmp, sizeof(gmmp));
    write_cmd(d, 0xE1, gmmn, sizeof(gmmn));
    write_cmd(d, 0xF0, (const uint8_t[]){0x3C}, 1);
    write_cmd(d, 0xF0, (const uint8_t[]){0x69}, 1);
    write_cmd(d, d->invert ? CMD_INVON : CMD_INVOFF, NULL, 0);
    write_cmd(d, CMD_SLPOUT, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(120));
    write_cmd(d, CMD_DISPON, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(120));
    return ESP_OK;
}

esp_err_t display_init(st7735_t *d, spi_host_device_t host, uint8_t controller,
                       int cs, int dc, int rst, int bl,
                       uint32_t clock_hz, bool bgr, bool invert)
{
    memset(d, 0, sizeof(*d));
    d->cs = cs;
    d->dc = dc;
    d->rst = rst;
    d->bl = bl;
    d->bgr = bgr;
    d->invert = invert;
    d->controller = controller;

    if (s_bus_lock == NULL) {
        s_bus_lock = xSemaphoreCreateRecursiveMutex();
    }

    // ST7735: 160x128 (20,480 px, 40 KB) fits internal DMA RAM.
    // ST7796S: 480x320 (153,600 px, 300 KB) lives in PSRAM and is flushed
    // through a small internal DMA bounce buffer.
    size_t max_px = (controller == DISPLAY_CTRL_ST7796S)
                        ? (size_t)480 * 320 : (size_t)160 * 128;
    size_t fb_bytes = max_px * 2;
    if (controller == DISPLAY_CTRL_ST7796S) {
        d->fb = heap_caps_malloc(fb_bytes,
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        d->fb_external = (d->fb != NULL);
        if (d->fb == NULL) {
            d->fb = heap_caps_malloc(fb_bytes,
                                     MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA |
                                         MALLOC_CAP_8BIT);
        }
        d->tx_stage_size = 16384;
        d->tx_stage = heap_caps_malloc(d->tx_stage_size,
                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA |
                                           MALLOC_CAP_8BIT);
        if (d->tx_stage == NULL) {
            ESP_LOGE(TAG, "display bounce buffer alloc failed");
            free(d->fb);
            d->fb = NULL;
            return ESP_ERR_NO_MEM;
        }
    } else {
        d->fb = heap_caps_malloc(fb_bytes,
                                 MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA |
                                     MALLOC_CAP_8BIT);
        d->fb_external = false;
        if (d->fb == NULL) {
            /* Internal RAM is tight once WiFi is linked; fall back to a
             * PSRAM framebuffer staged through a small internal DMA buffer. */
            d->fb = heap_caps_malloc(fb_bytes,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            d->fb_external = (d->fb != NULL);
            d->tx_stage_size = 16384;
            d->tx_stage = heap_caps_malloc(d->tx_stage_size,
                                           MALLOC_CAP_INTERNAL |
                                               MALLOC_CAP_DMA |
                                               MALLOC_CAP_8BIT);
            if (d->tx_stage == NULL) {
                ESP_LOGE(TAG, "display bounce buffer alloc failed");
                free(d->fb);
                d->fb = NULL;
                return ESP_ERR_NO_MEM;
            }
        }
    }
    if (d->fb == NULL) {
        ESP_LOGE(TAG, "framebuffer alloc failed (%u bytes)",
                 (unsigned)fb_bytes);
        return ESP_ERR_NO_MEM;
    }
    memset(d->fb, 0, fb_bytes);
    d->fb_pixels = max_px;

    uint64_t io_mask = (1ULL << cs) | (1ULL << dc) | (1ULL << rst);
    gpio_config_t io = {
        .pin_bit_mask = io_mask,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t io_err = gpio_config(&io);
    if (io_err != ESP_OK) {
        ESP_LOGE(TAG, "LCD control GPIO config failed: %s",
                 esp_err_to_name(io_err));
        free(d->fb);
        d->fb = NULL;
        free(d->tx_stage);
        d->tx_stage = NULL;
        return io_err;
    }

    d->bl_pwm = backlight_init_pin(d);
    d->bl_brightness = 100;

    cs_high(d);
    dc_data(d);
    gpio_set_level(rst, 1);

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = (int)clock_hz,
        .mode = 0,
        .spics_io_num = -1,   // manual CS
        .queue_size = 4,
    };
    esp_err_t ret = spi_bus_add_device(host, &devcfg, &d->spi);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device failed: %s", esp_err_to_name(ret));
        free(d->fb);
        d->fb = NULL;
        free(d->tx_stage);
        d->tx_stage = NULL;
        return ret;
    }

    // Hardware reset
    gpio_set_level(rst, 1);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(rst, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(rst, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    if (controller == DISPLAY_CTRL_ST7796S) {
        init_st7796s_panel(d);
    } else {
        init_st7735_panel(d);
    }

    st7735_set_rotation(d, 1);
    st7735_fill(d, ST_BLACK);
    st7735_flush(d);

    /* Re-assert the backlight after panel reset/init so a module that needs
     * the enable line stable after power-up always lights. */
    if (bl >= 0) {
        st7735_set_backlight(d, d->bl_brightness);
    }

    ESP_LOGI(TAG, "%s initialised: panel %ux%u (logical %ux%u x%u), spi %u Hz, bgr=%d inv=%d fb=%s, bl=%d",
             controller == DISPLAY_CTRL_ST7796S ? "ST7796S" : "ST7735",
             d->panel_width, d->panel_height, d->width, d->height,
             d->ui_scale, (unsigned)clock_hz, (int)bgr, (int)invert,
             d->fb_external ? "PSRAM" : "internal", bl);
    return ESP_OK;
}

esp_err_t st7735_init(st7735_t *d, spi_host_device_t host,
                      int cs, int dc, int rst, uint32_t clock_hz, bool bgr)
{
    return display_init(d, host, DISPLAY_CTRL_ST7735, cs, dc, rst, -1,
                        clock_hz, bgr, false);
}

void st7735_set_rotation(st7735_t *d, uint8_t rotation)
{
    d->rotation = rotation & 3;
    uint8_t madctl = 0;
    uint16_t pw = 0, ph = 0;
    if (d->controller == DISPLAY_CTRL_ST7796S) {
        static const uint8_t base[4] = {0x48, 0x28, 0x88, 0xE8};
        madctl = base[d->rotation];
        if (d->rotation == 0 || d->rotation == 2) {
            pw = 320;
            ph = 480;
        } else {
            pw = 480;
            ph = 320;
        }
        if (!d->bgr) {
            madctl &= (uint8_t)~0x08;
        }
    } else {
        switch (d->rotation) {
        case 0:
            madctl = 0xC0; // MX | MY
            pw = 128; ph = 160;
            break;
        case 1:
            madctl = 0xA0; // MY | MV
            pw = 160; ph = 128;
            break;
        case 2:
            madctl = 0x00;
            pw = 128; ph = 160;
            break;
        default:
            madctl = 0x60; // MX | MV
            pw = 160; ph = 128;
            break;
        }
        if (d->bgr) {
            madctl |= 0x08;
        }
    }
    d->panel_width = pw;
    d->panel_height = ph;
    d->ui_scale = (d->controller == DISPLAY_CTRL_ST7796S) ? 2 : 1;
    d->width = (uint16_t)(pw / d->ui_scale);
    d->height = (uint16_t)(ph / d->ui_scale);
    write_cmd(d, CMD_MADCTL, &madctl, 1);
}

void st7735_set_clip_rows(st7735_t *d, int y0, int y1)
{
    if (d == NULL) {
        return;
    }
    if (y0 < 0) y0 = 0;
    if (y1 > (int)d->height) y1 = (int)d->height;
    if (y1 < y0) y1 = y0;
    d->clip_on = true;
    d->clip_y0 = y0;
    d->clip_y1 = y1;
}

void st7735_clear_clip(st7735_t *d)
{
    if (d != NULL) {
        d->clip_on = false;
    }
}

void st7735_fill(st7735_t *d, uint16_t color)
{
    uint16_t c = bswap16(color);
    uint32_t n = (uint32_t)d->panel_width * d->panel_height;
    for (uint32_t i = 0; i < n; i++) {
        d->fb[i] = c;
    }
}

void st7735_fill_rect(st7735_t *d, int x, int y, int w, int h, uint16_t color)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > d->width)  { w = d->width - x; }
    if (y + h > d->height) { h = d->height - y; }
    if (d->clip_on) {
        if (y < d->clip_y0) { h -= d->clip_y0 - y; y = d->clip_y0; }
        if (y + h > d->clip_y1) { h = d->clip_y1 - y; }
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    const int s = d->ui_scale;
    const int px = x * s;
    const int py = y * s;
    const int pw = w * s;
    const int ph = h * s;
    const int stride = d->panel_width;
    uint16_t c = bswap16(color);
    for (int row = 0; row < ph; row++) {
        uint16_t *p = &d->fb[(py + row) * stride + px];
        for (int col = 0; col < pw; col++) {
            p[col] = c;
        }
    }
}

void st7735_draw_char(st7735_t *d, int x, int y, char ch,
                      uint16_t fg, uint16_t bg, int scale)
{
    if (scale < 1) {
        scale = 1;
    }
    if ((uint8_t)ch >= 128) {
        ch = '?';
    }
    for (int col = 0; col < 5; col++) {
        uint8_t line = font[(uint8_t)ch * 5 + col];
        for (int row = 0; row < 8; row++) {
            uint16_t color = (line & 0x01) ? fg : bg;
            st7735_fill_rect(d, x + col * scale, y + row * scale,
                             scale, scale, color);
            line >>= 1;
        }
    }
}

void st7735_draw_text(st7735_t *d, int x, int y, const char *text,
                      uint16_t fg, uint16_t bg, int scale)
{
    if (scale < 1) {
        scale = 1;
    }
    int cx = x;
    while (*text) {
        if (*text == '\n') {
            cx = x;
            y += 8 * scale;
            text++;
            continue;
        }
        st7735_draw_char(d, cx, y, *text, fg, bg, scale);
        cx += 6 * scale;
        text++;
    }
}

/* Synchronous staged flush for a PSRAM-backed framebuffer: the SPI DMA engine
 * must only transmit from internal RAM, so copy bounded chunks through
 * tx_stage. Called with caller not holding the bus lock. */
static void flush_rows_staged(st7735_t *d, int y, int rows)
{
    if (d == NULL || d->fb == NULL || d->tx_stage == NULL ||
        d->spi == NULL) {
        return;
    }
    if (y < 0) {
        rows += y;
        y = 0;
    }
    if (rows <= 0 || y >= (int)d->panel_height) {
        return;
    }
    if (y + rows > (int)d->panel_height) {
        rows = (int)d->panel_height - y;
    }

    st7735_bus_lock();
    set_window(d, 0, y, d->panel_width - 1, y + rows - 1);
    const size_t total = (size_t)d->panel_width * (size_t)rows * 2;
    const uint8_t *p = (const uint8_t *)d->fb +
                       (size_t)y * d->panel_width * 2;
    cs_low(d);
    dc_data(d);

    size_t off = 0;
    while (off < total) {
        size_t n = total - off;
        if (n > d->tx_stage_size) {
            n = d->tx_stage_size;
        }
        memcpy(d->tx_stage, p + off, n);
        if (spi_tx_dma(d, d->tx_stage, n) != ESP_OK) {
            break;
        }
        off += n;
    }
    cs_high(d);
    st7735_bus_unlock();
}

void st7735_flush_rows(st7735_t *d, int y, int rows)
{
    if (d == NULL || d->fb == NULL || d->spi == NULL) {
        return;
    }
    if (d->fb_external) {
        flush_rows_staged(d, y, rows);
        return;
    }
    if (y < 0) {
        rows += y;
        y = 0;
    }
    if (rows <= 0 || y >= (int)d->panel_height) {
        return;
    }
    if (y + rows > (int)d->panel_height) {
        rows = (int)d->panel_height - y;
    }

    st7735_bus_lock();
    set_window(d, 0, y, d->panel_width - 1, y + rows - 1);

    // S3 SPI hardware limit is 32768 bytes per transaction.
    const size_t total = (size_t)d->panel_width * (size_t)rows * 2;
    const uint8_t *p = (const uint8_t *)d->fb +
                       (size_t)y * d->panel_width * 2;
    cs_low(d);
    dc_data(d);
    for (size_t off = 0; off < total; off += 32768) {
        size_t n = total - off;
        if (n > 32768) {
            n = 32768;
        }
        if (spi_tx_dma(d, p + off, n) != ESP_OK) {
            break;
        }
    }
    cs_high(d);
    st7735_bus_unlock();
}

void st7735_flush_band_async(st7735_t *d, const uint16_t *pixels,
                             int y, int rows)
{
    if (d == NULL || pixels == NULL || d->spi == NULL) {
        return;
    }
    if (d->fb_external) {
        /* DMA cannot read PSRAM. The only valid external-framebuffer caller
         * passes the whole framebuffer base; other regions must use the
         * synchronous staged path (st7735_flush_rows / rows_async). */
        if (pixels == d->fb) {
            flush_rows_staged(d, y, rows);
        } else {
            ESP_LOGW(TAG, "async flush of PSRAM band skipped");
        }
        return;
    }
    if (y < 0) {
        rows += y;
        y = 0;
    }
    if (rows <= 0 || y >= (int)d->panel_height) {
        return;
    }
    if (y + rows > (int)d->panel_height) {
        rows = (int)d->panel_height - y;
    }

    st7735_bus_lock();   /* also completes any prior async transfer */
    set_window(d, 0, y, d->panel_width - 1, y + rows - 1);

    const size_t total = (size_t)d->panel_width * (size_t)rows * 2;
    const uint8_t *p = (const uint8_t *)pixels;
    const int cap = (int)(sizeof(s_async_tx) / sizeof(s_async_tx[0]));
    int count = 0;
    bool failed = false;

    cs_low(d);
    dc_data(d);
    for (size_t off = 0; off < total; off += 32768) {
        size_t n = total - off;
        if (n > 32768) {
            n = 32768;
        }
        if (count >= cap) {
            /* Wait for the current batch while keeping CS asserted so the
             * RAMWR data stream remains ordered, then reuse the slots. */
            for (int i = 0; i < count; i++) {
                spi_transaction_t *done = NULL;
                esp_err_t werr = spi_device_get_trans_result(
                    d->spi, &done, portMAX_DELAY);
                if (werr != ESP_OK) {
                    ESP_LOGE(TAG, "async SPI wait failed: %s",
                             esp_err_to_name(werr));
                    failed = true;
                    break;
                }
            }
            count = 0;
            if (failed) {
                break;
            }
        }
        memset(&s_async_tx[count], 0, sizeof(s_async_tx[count]));
        s_async_tx[count].length = n * 8;
        s_async_tx[count].tx_buffer = (void *)(p + off);
        esp_err_t qerr = spi_device_queue_trans(d->spi, &s_async_tx[count],
                                                portMAX_DELAY);
        if (qerr != ESP_OK) {
            ESP_LOGE(TAG, "SPI async queue failed: %s",
                     esp_err_to_name(qerr));
            failed = true;
            break;
        }
        count++;
    }
    if (failed) {
        /* Drain whatever was already queued before releasing the bus. */
        for (int i = 0; i < count; i++) {
            spi_transaction_t *done = NULL;
            (void)spi_device_get_trans_result(d->spi, &done, portMAX_DELAY);
        }
        cs_high(d);
        s_async_active = false;
        s_async_count = 0;
        s_async_dev = NULL;
    } else if (count > 0) {
        s_async_dev = d;
        s_async_count = count;
        s_async_active = true;
    } else {
        cs_high(d);
    }
    /* Intentionally release the mutex while DMA is still in flight; the next
     * bus_lock() (from the next frame's async flush or any synchronous user)
     * finishes the transfer before touching the bus/framebuffer again. */
    st7735_bus_unlock();
}

void st7735_flush_rows_async(st7735_t *d, int y, int rows)
{
    if (d == NULL) {
        return;
    }
    if (d->fb_external) {
        flush_rows_staged(d, y, rows);
        return;
    }
    if (y < 0) {
        rows += y;
        y = 0;
    }
    if (rows <= 0 || y >= (int)d->panel_height) {
        return;
    }
    if (y + rows > (int)d->panel_height) {
        rows = (int)d->panel_height - y;
    }
    st7735_flush_band_async(d, d->fb + (size_t)y * d->panel_width, y, rows);
}

void st7735_flush_wait(void)
{
    st7735_bus_lock();
    st7735_bus_unlock();
}

void st7735_draw_rgb565_image(st7735_t *d, int x, int y, int w, int h,
                              const uint16_t *src, int src_w, int src_h)
{
    if (d == NULL || d->fb == NULL || src == NULL ||
        src_w <= 0 || src_h <= 0 || w <= 0 || h <= 0) {
        return;
    }
    int x0 = x;
    int y0 = y;
    int x1 = x + w;
    int y1 = y + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)d->width) x1 = d->width;
    if (y1 > (int)d->height) y1 = d->height;
    if (d->clip_on) {
        if (y0 < d->clip_y0) y0 = d->clip_y0;
        if (y1 > d->clip_y1) y1 = d->clip_y1;
    }
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    const int scale = d->ui_scale;
    const int stride = d->panel_width;
    for (int ly = y0; ly < y1; ly++) {
        int sy = ((ly - y) * src_h) / h;
        if (sy >= src_h) sy = src_h - 1;
        const uint16_t *srow = src + sy * src_w;
        int py = ly * scale;
        for (int lx = x0; lx < x1; lx++) {
            int sx = ((lx - x) * src_w) / w;
            if (sx >= src_w) sx = src_w - 1;
            uint16_t c = bswap16(srow[sx]);
            int px = lx * scale;
            for (int dy = 0; dy < scale; dy++) {
                uint16_t *dst = &d->fb[(py + dy) * stride + px];
                for (int dx = 0; dx < scale; dx++) {
                    dst[dx] = c;
                }
            }
        }
    }
}

void st7735_draw_text_trans(st7735_t *d, int x, int y, const char *text,
                            uint16_t fg, int scale)
{
    if (scale < 1) {
        scale = 1;
    }
    int cx = x;
    while (*text) {
        if (*text == '\n') {
            cx = x;
            y += 8 * scale;
            text++;
            continue;
        }
        unsigned char ch = (unsigned char)*text;
        if (ch >= 128) {
            ch = '?';
        }
        for (int col = 0; col < 5; col++) {
            uint8_t line = font[ch * 5 + col];
            for (int row = 0; row < 8; row++) {
                if (line & 0x01) {
                    st7735_fill_rect(d, cx + col * scale, y + row * scale,
                                     scale, scale, fg);
                }
                line >>= 1;
            }
        }
        cx += 6 * scale;
        text++;
    }
}

void st7735_blend_rect(st7735_t *d, int x, int y, int w, int h,
                       uint16_t color, uint8_t alpha)
{
    if (alpha == 0 || w <= 0 || h <= 0) {
        return;
    }
    if (alpha == 255) {
        st7735_fill_rect(d, x, y, w, h, color);
        return;
    }
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > d->width)  { w = d->width - x; }
    if (y + h > d->height) { h = d->height - y; }
    if (d->clip_on) {
        if (y < d->clip_y0) { h -= d->clip_y0 - y; y = d->clip_y0; }
        if (y + h > d->clip_y1) { h = d->clip_y1 - y; }
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    const int s = d->ui_scale;
    const int px = x * s;
    const int py = y * s;
    const int pw = w * s;
    const int ph = h * s;
    const int stride = d->panel_width;
    const int sr = (color >> 11) & 0x1F;
    const int sg = (color >> 5) & 0x3F;
    const int sb = color & 0x1F;
    const int a = alpha;
    const int inv = 256 - a;
    for (int row = 0; row < ph; row++) {
        uint16_t *p = &d->fb[(py + row) * stride + px];
        int col = 0;
        if ((px & 1) == 0) {
            for (; col + 1 < pw; col += 2) {
                uint16_t raw0 = __builtin_bswap16(p[col]);
                uint16_t raw1 = __builtin_bswap16(p[col + 1]);
                int r0 = (sr * a + ((raw0 >> 11) & 0x1F) * inv) >> 8;
                int g0 = (sg * a + ((raw0 >> 5) & 0x3F) * inv) >> 8;
                int b0 = (sb * a + (raw0 & 0x1F) * inv) >> 8;
                int r1 = (sr * a + ((raw1 >> 11) & 0x1F) * inv) >> 8;
                int g1 = (sg * a + ((raw1 >> 5) & 0x3F) * inv) >> 8;
                int b1 = (sb * a + (raw1 & 0x1F) * inv) >> 8;
                uint32_t o0 = __builtin_bswap16(
                    (uint16_t)((r0 << 11) | (g0 << 5) | b0));
                uint32_t o1 = __builtin_bswap16(
                    (uint16_t)((r1 << 11) | (g1 << 5) | b1));
                *(uint32_t *)&p[col] = o0 | (o1 << 16);
            }
        }
        for (; col < pw; col++) {
            uint16_t raw = __builtin_bswap16(p[col]);
            int r = (sr * a + ((raw >> 11) & 0x1F) * inv) >> 8;
            int g = (sg * a + ((raw >> 5) & 0x3F) * inv) >> 8;
            int b = (sb * a + (raw & 0x1F) * inv) >> 8;
            p[col] = __builtin_bswap16(
                (uint16_t)((r << 11) | (g << 5) | b));
        }
    }
}

void st7735_flush(st7735_t *d)
{
    if (d == NULL) {
        return;
    }
    st7735_flush_rows(d, 0, d->panel_height);
}
