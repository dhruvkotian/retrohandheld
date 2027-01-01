#include "touch.h"
#include "board_pins.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"

static const char *TAG = "touch";

#if BOARD_TOUCH_ENABLED

#define XPT_X_CMD 0xD0
#define XPT_Y_CMD 0x90
#define XPT_RAW_MIN 200
#define XPT_RAW_MAX 3900
#define XPT_VALID_MIN 20
#define XPT_VALID_MAX 4075

static void delay(void)
{
    esp_rom_delay_us(2);
}

static uint16_t xpt_read(uint8_t cmd)
{
    gpio_set_level(PIN_TOUCH_CS, 0);
    gpio_set_level(PIN_TOUCH_CLK, 0);

    for (int i = 7; i >= 0; i--) {
        gpio_set_level(PIN_TOUCH_DIN, (cmd >> i) & 1);
        delay();
        gpio_set_level(PIN_TOUCH_CLK, 1);
        delay();
        gpio_set_level(PIN_TOUCH_CLK, 0);
        delay();
    }

    uint32_t val = 0;
    for (int i = 15; i >= 0; i--) {
        gpio_set_level(PIN_TOUCH_CLK, 1);
        delay();
        int bit = gpio_get_level(PIN_TOUCH_DOUT) ? 1 : 0;
        val = (val << 1) | (uint32_t)bit;
        gpio_set_level(PIN_TOUCH_CLK, 0);
        delay();
    }
    gpio_set_level(PIN_TOUCH_CS, 1);
    return (uint16_t)((val >> 3) & 0x0FFFu);
}

void touch_init(void)
{
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << PIN_TOUCH_CLK) | (1ULL << PIN_TOUCH_CS) |
                        (1ULL << PIN_TOUCH_DIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&out);
    gpio_config_t in = {
        .pin_bit_mask = (1ULL << PIN_TOUCH_DOUT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
#if PIN_TOUCH_IRQ >= 0
    in.pin_bit_mask |= (1ULL << PIN_TOUCH_IRQ);
#endif
    gpio_config(&in);
    gpio_set_level(PIN_TOUCH_CS, 1);
    gpio_set_level(PIN_TOUCH_CLK, 0);
    ESP_LOGI(TAG, "XPT2046 ready: CLK=%d CS=%d DIN=%d DOUT=%d IRQ=%d",
             PIN_TOUCH_CLK, PIN_TOUCH_CS, PIN_TOUCH_DIN, PIN_TOUCH_DOUT,
             PIN_TOUCH_IRQ);
}

bool touch_available(void)
{
    return true;
}

bool touch_poll(int *x, int *y, int width, int height)
{
    if (width <= 0 || height <= 0) {
        return false;
    }
#if PIN_TOUCH_IRQ >= 0
    if (gpio_get_level(PIN_TOUCH_IRQ) != 0) {
        return false;
    }
#endif
    /* Accept any valid contact immediately so quick taps register without
     * a long press. Untouched readings sit at the ADC rails (X=0, Y=4095);
     * each axis is sampled twice and both samples must be in range, which
     * rejects single-sample bus noise without delaying real touches. */
    uint16_t rx1 = xpt_read(XPT_X_CMD);
    uint16_t ry1 = xpt_read(XPT_Y_CMD);
    uint16_t rx2 = xpt_read(XPT_X_CMD);
    uint16_t ry2 = xpt_read(XPT_Y_CMD);
    if (rx1 < XPT_VALID_MIN || rx1 > XPT_VALID_MAX ||
        ry1 < XPT_VALID_MIN || ry1 > XPT_VALID_MAX ||
        rx2 < XPT_VALID_MIN || rx2 > XPT_VALID_MAX ||
        ry2 < XPT_VALID_MIN || ry2 > XPT_VALID_MAX) {
        return false;
    }
    int rx = (int)((rx1 + rx2) / 2);
    int ry = (int)((ry1 + ry2) / 2);
    int tx = TOUCH_SWAP_XY ? ry : rx;
    int ty = TOUCH_SWAP_XY ? rx : ry;
    if (TOUCH_INVERT_X) {
        tx = 4095 - tx;
    }
    if (TOUCH_INVERT_Y) {
        ty = 4095 - ty;
    }
    if (tx < XPT_RAW_MIN) tx = XPT_RAW_MIN;
    if (tx > XPT_RAW_MAX) tx = XPT_RAW_MAX;
    if (ty < XPT_RAW_MIN) ty = XPT_RAW_MIN;
    if (ty > XPT_RAW_MAX) ty = XPT_RAW_MAX;
    int lx = (tx - XPT_RAW_MIN) * (width - 1) / (XPT_RAW_MAX - XPT_RAW_MIN);
    int ly = (ty - XPT_RAW_MIN) * (height - 1) / (XPT_RAW_MAX - XPT_RAW_MIN);
    if (x != NULL) {
        *x = lx;
    }
    if (y != NULL) {
        *y = ly;
    }
    return true;
}

#else

void touch_init(void)
{
    ESP_LOGI(TAG, "touch disabled in board configuration");
}

bool touch_available(void)
{
    return false;
}

bool touch_poll(int *x, int *y, int width, int height)
{
    (void)x;
    (void)y;
    (void)width;
    (void)height;
    return false;
}

#endif
