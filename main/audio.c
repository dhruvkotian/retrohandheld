#include "audio.h"

#include <stdbool.h>
#include <string.h>

#include "board_pins.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#if BOARD_AUDIO_DEV != BOARD_AUDIO_NONE
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#if BOARD_AUDIO_DEV == BOARD_AUDIO_ES8311
#include "driver/i2c_master.h"
#endif
#endif

static const char *TAG = "audio";

#define AUDIO_NVS_NS "espgba"
#define AUDIO_NVS_VOLUME "vol"
#define AUDIO_NVS_ENABLED "audio_on"
#define AUDIO_DEFAULT_VOLUME 80

/* Ring buffer in PSRAM: ~86 ms at 47.782 kHz stereo 16-bit. The producer is the
 * GBA sound callback on the emulator task; the consumer is the I2S writer. */
#define AUDIO_RING_BYTES 16384u
#define AUDIO_RING_MASK (AUDIO_RING_BYTES - 1u)
#define AUDIO_CHUNK_BYTES 4096u
#define AUDIO_SILENCE_BYTES 1920u /* 10 ms of stereo 16-bit silence */

static volatile uint8_t s_volume = AUDIO_DEFAULT_VOLUME;
static volatile bool s_enabled;
static bool s_prefs_loaded;

#if BOARD_AUDIO_DEV != BOARD_AUDIO_NONE
static i2s_chan_handle_t s_tx;
#if BOARD_AUDIO_DEV == BOARD_AUDIO_ES8311
static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_es8311;
#endif
static uint8_t *s_ring;
static uint8_t *s_out;
static volatile uint32_t s_wr;
static volatile uint32_t s_rd;
static volatile bool s_audio_ready;
static bool s_audio_init_tried;
static TaskHandle_t s_audio_task;
#endif

static void load_prefs(void)
{
    if (s_prefs_loaded) {
        return;
    }
    s_prefs_loaded = true;
    s_enabled = false;
    nvs_handle_t h;
    if (nvs_open(AUDIO_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = AUDIO_DEFAULT_VOLUME;
        if (nvs_get_u8(h, AUDIO_NVS_VOLUME, &v) == ESP_OK && v <= 100) {
            s_volume = v;
        }
        uint8_t en = 0;
        if (nvs_get_u8(h, AUDIO_NVS_ENABLED, &en) == ESP_OK && en <= 1) {
            s_enabled = en != 0;
        }
        nvs_close(h);
    }
}

static void store_volume(void)
{
    nvs_handle_t h;
    if (nvs_open(AUDIO_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, AUDIO_NVS_VOLUME, s_volume);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void store_enabled(void)
{
    nvs_handle_t h;
    if (nvs_open(AUDIO_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, AUDIO_NVS_ENABLED, s_enabled ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool audio_hardware_available(void)
{
#if BOARD_AUDIO_DEV != BOARD_AUDIO_NONE
    return true;
#else
    return false;
#endif
}

bool audio_is_enabled(void)
{
    load_prefs();
    return audio_hardware_available() && s_enabled;
}

void audio_set_enabled(bool enabled)
{
    load_prefs();
    if (!audio_hardware_available()) {
        return;
    }
    if (s_enabled == enabled) {
        return;
    }
    s_enabled = enabled;
    store_enabled();
    ESP_LOGI(TAG, "audio %s", enabled ? "enabled" : "disabled");
}

int audio_get_volume(void)
{
    load_prefs();
    return (int)s_volume;
}

void audio_set_volume(int percent)
{
    load_prefs();
    if (!audio_is_enabled()) {
        return;
    }
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }
    if ((uint8_t)percent == s_volume) {
        return;
    }
    s_volume = (uint8_t)percent;
    store_volume();
    ESP_LOGI(TAG, "volume %d%%", percent);
}

void audio_adjust_volume(int delta)
{
    if (!audio_is_enabled()) {
        return;
    }
    audio_set_volume(audio_get_volume() + delta);
}

#if BOARD_AUDIO_DEV != BOARD_AUDIO_NONE

#if BOARD_AUDIO_DEV == BOARD_AUDIO_ES8311

static esp_err_t es_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_es8311, buf, sizeof(buf), 100);
}

static esp_err_t es_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_es8311, &reg, 1, val, 1, 100);
}

static esp_err_t es_update(uint8_t reg, uint8_t clear_mask, uint8_t set_mask)
{
    uint8_t val = 0;
    esp_err_t ret = es_read(reg, &val);
    if (ret != ESP_OK) {
        return ret;
    }
    val = (uint8_t)((val & (uint8_t)~clear_mask) | set_mask);
    return es_write(reg, val);
}

#define ES_W(reg, val) do { \
    esp_err_t _ret = es_write((reg), (val)); \
    if (_ret != ESP_OK) return _ret; \
} while (0)

#define ES_U(reg, clr, set) do { \
    esp_err_t _ret = es_update((reg), (clr), (set)); \
    if (_ret != ESP_OK) return _ret; \
} while (0)

/* Minimal ES8311 DAC-only bring-up for 47.782 kHz, 16-bit standard I2S.
 * Register sequence follows Espressif's esp_codec_dev ES8311 driver.
 * When no MCLK pin is configured the codec derives its internal clock from
 * BCLK (x8) so only BCLK/WS/DIN are required on the I2S side. */
static esp_err_t es8311_init_codec(void)
{
    uint8_t reg = 0;
    esp_err_t ret = es_read(0x0D, &reg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ES8311 not responding at I2C address 0x%02x: %s",
                 (int)CONFIG_BOARD_AUDIO_ES8311_ADDR, esp_err_to_name(ret));
        return ret;
    }
    if (reg != 0xFA) {
        ES_W(0x0D, 0xFA);
    }
    /* Open/initialise sequence. */
    ES_W(0x44, 0x08);
    ES_W(0x44, 0x08);
    ES_W(0x01, 0x30);
    ES_W(0x02, 0x00);
    ES_W(0x03, 0x10);
    ES_W(0x16, 0x24);
    ES_W(0x04, 0x10);
    ES_W(0x05, 0x00);
    ES_W(0x0B, 0x00);
    ES_W(0x0C, 0x00);
    ES_W(0x10, 0x1F);
    ES_W(0x11, 0x7F);
    ES_W(0x00, 0x80);
    /* Slave mode (ESP32 generates BCLK/WS). */
    ES_U(0x00, 0x40, 0x00);
#if CONFIG_BOARD_AUDIO_I2S_MCLK >= 0
    const bool use_mclk = true;
#else
    const bool use_mclk = false;
#endif
    ES_W(0x01, use_mclk ? 0x3F : 0xBF);
    ES_U(0x06, 0x20, 0x00);
    ES_W(0x13, 0x10);
    ES_W(0x1B, 0x0A);
    ES_W(0x1C, 0x6A);
    ES_W(0x44, 0x58);

    /* 16-bit, standard I2S format. */
    ES_U(0x09, 0x00, 0x0C);
    ES_U(0x0A, 0x00, 0x0C);
    ES_U(0x09, 0x03, 0x00);
    ES_U(0x0A, 0x03, 0x00);

    /* 47.782 kHz coefficient (same 256x fs clock ratio) from the 12.288 MHz (256 * fs) table. */
    ES_U(0x02, 0x78, use_mclk ? 0x00 : 0x18);
    ES_W(0x05, 0x00);
    ES_U(0x03, 0x7F, 0x10);
    ES_U(0x04, 0x7F, 0x10);
    ES_U(0x07, 0x3F, 0x00);
    ES_W(0x08, 0xFF);
    ES_U(0x06, 0x1F, 0x03);

    /* Start DAC and unmute at 0 dB hardware gain; software controls volume. */
    ES_W(0x00, 0x80);
    ES_W(0x01, use_mclk ? 0x3F : 0xBF);
    ES_U(0x09, 0x40, 0x00);
    ES_U(0x0A, 0x40, 0x00);
    ES_W(0x17, 0xBF);
    ES_W(0x0E, 0x02);
    ES_W(0x12, 0x00);
    ES_W(0x14, 0x1A);
    ES_U(0x14, 0x40, 0x00);
    ES_W(0x0D, 0x01);
    ES_W(0x15, 0x40);
    ES_W(0x37, 0x08);
    ES_W(0x45, 0x00);
    ES_U(0x31, 0x60, 0x00);
    ES_W(0x32, 0xBF);

#if CONFIG_BOARD_AUDIO_ES8311_PA >= 0
    gpio_config_t pa = {
        .pin_bit_mask = 1ULL << CONFIG_BOARD_AUDIO_ES8311_PA,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&pa);
    gpio_set_level(CONFIG_BOARD_AUDIO_ES8311_PA, 1);
#endif
    return ESP_OK;
}

static esp_err_t es8311_bus_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = CONFIG_BOARD_AUDIO_ES8311_SDA,
        .scl_io_num = CONFIG_BOARD_AUDIO_ES8311_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t ret = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = CONFIG_BOARD_AUDIO_ES8311_ADDR,
        .scl_speed_hz = 100000,
    };
    ret = i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_es8311);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C device add failed: %s", esp_err_to_name(ret));
        i2c_del_master_bus(s_i2c_bus);
        s_i2c_bus = NULL;
        return ret;
    }
    return ESP_OK;
}

#endif /* BOARD_AUDIO_DEV == BOARD_AUDIO_ES8311 */

static const char *audio_device_name(void)
{
#if BOARD_AUDIO_DEV == BOARD_AUDIO_MAX98357
    return "MAX98357A";
#elif BOARD_AUDIO_DEV == BOARD_AUDIO_PCM5102
    return "PCM5102A";
#elif BOARD_AUDIO_DEV == BOARD_AUDIO_ES8311
    return "ES8311";
#else
    return "none";
#endif
}

static void audio_task(void *arg)
{
    (void)arg;
    size_t written = 0;
    while (1) {
        uint32_t wr = __atomic_load_n(&s_wr, __ATOMIC_ACQUIRE);
        if (!s_enabled) {
            /* Audio disabled at runtime: drop queued samples and keep the
             * I2S link alive with silence so the amp stays quiet. */
            __atomic_store_n(&s_rd, wr, __ATOMIC_RELEASE);
            memset(s_out, 0, AUDIO_SILENCE_BYTES);
            if (i2s_channel_write(s_tx, s_out, AUDIO_SILENCE_BYTES,
                                  &written, portMAX_DELAY) != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            continue;
        }
        uint32_t rd = s_rd;
        uint32_t avail = wr - rd;
        if (avail < 4u) {
            /* Wait a little for the next emulated frame before injecting
             * silence; this avoids gaps if producer/consumer jitter briefly. */
            vTaskDelay(pdMS_TO_TICKS(2));
            wr = __atomic_load_n(&s_wr, __ATOMIC_ACQUIRE);
            avail = wr - rd;
            if (avail < 4u) {
                memset(s_out, 0, AUDIO_SILENCE_BYTES);
                if (i2s_channel_write(s_tx, s_out, AUDIO_SILENCE_BYTES,
                                      &written, portMAX_DELAY) != ESP_OK) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
                continue;
            }
        }
        if (avail > AUDIO_CHUNK_BYTES) {
            avail = AUDIO_CHUNK_BYTES;
        }
        avail &= ~3u;
        const uint32_t pos = rd & AUDIO_RING_MASK;
        uint32_t first = AUDIO_RING_BYTES - pos;
        if (first > avail) {
            first = avail;
        }
        memcpy(s_out, s_ring + pos, first);
        if (avail > first) {
            memcpy(s_out + first, s_ring, avail - first);
        }
        __atomic_store_n(&s_rd, rd + avail, __ATOMIC_RELEASE);

        int vol = (int)s_volume;
        int16_t *pcm = (int16_t *)s_out;
        size_t samples = avail / 2u;
        if (vol <= 0) {
            memset(s_out, 0, avail);
        } else if (vol < 100) {
            for (size_t i = 0; i < samples; i++) {
                pcm[i] = (int16_t)(((int32_t)pcm[i] * vol) / 100);
            }
        }
        if (i2s_channel_write(s_tx, s_out, avail, &written,
                              portMAX_DELAY) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

static bool audio_i2s_start(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0,
                                                            I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 4;
    chan_cfg.dma_frame_num = 240;
    chan_cfg.auto_clear = true;
    esp_err_t ret = i2s_new_channel(&chan_cfg, &s_tx, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S channel alloc failed: %s", esp_err_to_name(ret));
        return false;
    }
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
#if CONFIG_BOARD_AUDIO_I2S_MCLK >= 0
            .mclk = (gpio_num_t)CONFIG_BOARD_AUDIO_I2S_MCLK,
#else
            .mclk = I2S_GPIO_UNUSED,
#endif
            .bclk = (gpio_num_t)CONFIG_BOARD_AUDIO_I2S_BCLK,
            .ws = (gpio_num_t)CONFIG_BOARD_AUDIO_I2S_WS,
            .dout = (gpio_num_t)CONFIG_BOARD_AUDIO_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    ret = i2s_channel_init_std_mode(s_tx, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S std init failed: %s", esp_err_to_name(ret));
        i2s_del_channel(s_tx);
        s_tx = NULL;
        return false;
    }
    ret = i2s_channel_enable(s_tx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S enable failed: %s", esp_err_to_name(ret));
        i2s_del_channel(s_tx);
        s_tx = NULL;
        return false;
    }
    return true;
}

void audio_init(void)
{
    load_prefs();
    if (s_audio_init_tried) {
        return;
    }
    if (!audio_is_enabled()) {
        ESP_LOGI(TAG, "output=%s disabled (enable in Settings > Audio)",
                 audio_device_name());
        return;
    }
    s_audio_init_tried = true;

    if (!audio_i2s_start()) {
        return;
    }

#if BOARD_AUDIO_DEV == BOARD_AUDIO_ES8311
    if (es8311_bus_init() != ESP_OK || es8311_init_codec() != ESP_OK) {
        i2s_channel_disable(s_tx);
        i2s_del_channel(s_tx);
        s_tx = NULL;
        return;
    }
#endif

    s_ring = (uint8_t *)heap_caps_malloc(AUDIO_RING_BYTES,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_ring == NULL) {
        s_ring = (uint8_t *)heap_caps_malloc(AUDIO_RING_BYTES,
                                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    s_out = (uint8_t *)heap_caps_malloc(AUDIO_CHUNK_BYTES,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA |
                                            MALLOC_CAP_8BIT);
    if (s_ring == NULL || s_out == NULL) {
        ESP_LOGE(TAG, "audio buffers allocation failed");
        if (s_ring != NULL) {
            heap_caps_free(s_ring);
            s_ring = NULL;
        }
        if (s_out != NULL) {
            heap_caps_free(s_out);
            s_out = NULL;
        }
        i2s_channel_disable(s_tx);
        i2s_del_channel(s_tx);
        s_tx = NULL;
        return;
    }
    memset(s_out, 0, AUDIO_CHUNK_BYTES);
    s_wr = 0;
    s_rd = 0;
    s_audio_ready = true;
    if (xTaskCreatePinnedToCore(audio_task, "audio", 3072, NULL, 6,
                                &s_audio_task, 0) != pdPASS) {
        ESP_LOGE(TAG, "audio task creation failed");
        s_audio_ready = false;
        s_audio_task = NULL;
        i2s_channel_disable(s_tx);
        i2s_del_channel(s_tx);
        s_tx = NULL;
        return;
    }
    ESP_LOGI(TAG, "output=%s enabled, i2s BCLK=%d WS=%d DOUT=%d MCLK=%d volume=%d%%",
             audio_device_name(),
             CONFIG_BOARD_AUDIO_I2S_BCLK, CONFIG_BOARD_AUDIO_I2S_WS,
             CONFIG_BOARD_AUDIO_I2S_DOUT, CONFIG_BOARD_AUDIO_I2S_MCLK,
             (int)s_volume);
}

void audio_write_samples(const int16_t *samples, size_t count)
{
    if (!s_audio_ready || !s_enabled || samples == NULL || count < 2) {
        return;
    }
    /* Keep the ring frame-aligned: discard a trailing half stereo pair. */
    count &= ~(size_t)1;
    const uint32_t bytes = (uint32_t)(count * sizeof(int16_t));
    uint32_t wr = s_wr;
    uint32_t rd = __atomic_load_n(&s_rd, __ATOMIC_ACQUIRE);
    if (wr - rd + bytes > AUDIO_RING_BYTES) {
        return; /* drop this chunk rather than blocking the emulator */
    }
    const uint32_t pos = wr & AUDIO_RING_MASK;
    uint32_t first = AUDIO_RING_BYTES - pos;
    if (first > bytes) {
        first = bytes;
    }
    memcpy(s_ring + pos, samples, first);
    if (bytes > first) {
        memcpy(s_ring, (const uint8_t *)samples + first, bytes - first);
    }
    __atomic_store_n(&s_wr, wr + bytes, __ATOMIC_RELEASE);
}

#else /* BOARD_AUDIO_DEV == BOARD_AUDIO_NONE */

void audio_init(void)
{
    load_prefs();
    ESP_LOGI(TAG, "output=none (silent pacing), volume=%d%%",
             (int)s_volume);
}

void audio_write_samples(const int16_t *samples, size_t count)
{
    (void)samples;
    (void)count;
}

#endif
