#include "buttons.h"
#include "board_pins.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "buttons";

static const int s_pins[BTN_COUNT] = {
    [BTN_UP]     = PIN_BTN_UP,
    [BTN_DOWN]   = PIN_BTN_DOWN,
    [BTN_LEFT]   = PIN_BTN_LEFT,
    [BTN_RIGHT]  = PIN_BTN_RIGHT,
    [BTN_A]      = PIN_BTN_A,
    [BTN_B]      = PIN_BTN_B,
    [BTN_SELECT] = PIN_BTN_SELECT,
    [BTN_START]  = PIN_BTN_START,
    [BTN_L]      = PIN_BTN_L,
    [BTN_R]      = PIN_BTN_R,
};

static const char *s_names[BTN_COUNT] = {
    [BTN_UP]     = "UP",
    [BTN_DOWN]   = "DOWN",
    [BTN_LEFT]   = "LEFT",
    [BTN_RIGHT]  = "RIGHT",
    [BTN_A]      = "A",
    [BTN_B]      = "B",
    [BTN_SELECT] = "SELECT",
    [BTN_START]  = "START",
    [BTN_L]      = "L",
    [BTN_R]      = "R",
};

static bool s_raw_last[BTN_COUNT];
static bool s_stable[BTN_COUNT];
static TickType_t s_changed_at[BTN_COUNT];

#define DEBOUNCE_TICKS pdMS_TO_TICKS(25)

void buttons_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 0,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    for (int i = 0; i < BTN_COUNT; i++) {
        cfg.pin_bit_mask |= (1ULL << s_pins[i]);
    }
    esp_err_t cfg_err = gpio_config(&cfg);
    if (cfg_err != ESP_OK) {
        ESP_LOGE(TAG, "button GPIO config failed: %s",
                 esp_err_to_name(cfg_err));
    }

    // Let the pull-ups settle before taking the initial "released" state.
    vTaskDelay(pdMS_TO_TICKS(20));
    TickType_t now = xTaskGetTickCount();
    for (int i = 0; i < BTN_COUNT; i++) {
        // Active low: 0 means pressed.
        s_raw_last[i] = (gpio_get_level(s_pins[i]) == 0);
        s_stable[i] = s_raw_last[i];
        s_changed_at[i] = now;
        if (s_stable[i]) {
            ESP_LOGW(TAG, "button %s (GPIO%d) reads LOW at boot - check wiring",
                     s_names[i], s_pins[i]);
        }
    }
    ESP_LOGI(TAG, "initialised %d buttons with internal pull-ups", BTN_COUNT);
}

button_id_t buttons_scan(void)
{
    TickType_t now = xTaskGetTickCount();
    button_id_t pressed = BTN_COUNT;

    for (int i = 0; i < BTN_COUNT; i++) {
        bool raw = (gpio_get_level(s_pins[i]) == 0);
        if (raw != s_raw_last[i]) {
            s_raw_last[i] = raw;
            s_changed_at[i] = now;
        }
        if (raw != s_stable[i] && (now - s_changed_at[i]) >= DEBOUNCE_TICKS) {
            s_stable[i] = raw;
            if (raw && pressed == BTN_COUNT) {
                pressed = (button_id_t)i;
            }
        }
    }
    return pressed;
}

bool button_is_down(button_id_t id)
{
    if (id >= BTN_COUNT) {
        return false;
    }
    return s_stable[id];
}

const char *button_name(button_id_t id)
{
    if (id >= BTN_COUNT) {
        return "?";
    }
    return s_names[id];
}
