#include "sd_card.h"
#include "board_pins.h"
#include "st7735.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "sd_card";
static bool s_mounted;

bool sd_card_is_mounted(void)
{
    return s_mounted;
}

static int has_suffix_ci(const char *name, const char *suffix)
{
    size_t n = strlen(name);
    size_t s = strlen(suffix);
    if (n < s) {
        return 0;
    }
    for (size_t i = 0; i < s; i++) {
        if (tolower((unsigned char)name[n - s + i]) !=
            tolower((unsigned char)suffix[i])) {
            return 0;
        }
    }
    return 1;
}

static int rom_compare(const void *a, const void *b)
{
    const rom_entry_t *ra = (const rom_entry_t *)a;
    const rom_entry_t *rb = (const rom_entry_t *)b;
    return strcasecmp(ra->name, rb->name);
}

static void sd_bus_prepare(void)
{
    // Keep SD CS deselected and give MISO a defined idle level.  Without a
    // pull-up, a loose jumper leaves MISO floating and cards fail to answer.
    gpio_config_t cs_cfg = {
        .pin_bit_mask = (1ULL << PIN_SD_CS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cs_cfg);
    gpio_set_level(PIN_SD_CS, 1);
    gpio_set_pull_mode(PIN_SPI_MISO, GPIO_PULLUP_ONLY);
}

esp_err_t sd_card_mount(sdmmc_card_t **out_card)
{
    // The display shares SPI2 and can leave an async DMA transfer pending.
    // Serialize the whole mount sequence so card commands never interleave
    // with LCD traffic (recursive lock: callers may already hold it).
    st7735_bus_lock();
    s_mounted = false;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 8,
        .allocation_unit_size = 16 * 1024,
    };

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    // SDSPI probes at 400 kHz and switches to max_freq_khz after init.
    // 10 MHz is safer than 20 MHz on the shared breadboard SPI bus.
    host.max_freq_khz = 10000;

    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = PIN_SD_CS;
    slot_config.host_id = SPI2_HOST;

    sdmmc_card_t *card = NULL;
    esp_err_t ret = ESP_FAIL;

    // Give the card time to finish its own power-on reset after the display
    // initialisation has already run.
    sd_bus_prepare();
    vTaskDelay(pdMS_TO_TICKS(250));

    const int max_attempts = 8;
    for (int attempt = 1; attempt <= max_attempts; attempt++) {
        sd_bus_prepare();
        ret = esp_vfs_fat_sdspi_mount(SD_MOUNT_POINT, &host, &slot_config,
                                      &mount_config, &card);
        if (ret == ESP_OK) {
            s_mounted = true;
            ESP_LOGI(TAG, "mounted on attempt %d", attempt);
            sdmmc_card_print_info(stdout, card);
            if (out_card != NULL) {
                *out_card = card;
            }
            st7735_bus_unlock();
            return ESP_OK;
        }
        ESP_LOGW(TAG, "mount attempt %d/%d failed: %s (0x%x)",
                 attempt, max_attempts, esp_err_to_name(ret), ret);
        // Keep CS high between attempts so a half-selected card cannot latch
        // stray clocks.  Back off progressively for contact/power settling.
        sd_bus_prepare();
        if (attempt < max_attempts) {
            vTaskDelay(pdMS_TO_TICKS(120 + attempt * 40));
        }
    }

    ESP_LOGE(TAG, "mount failed after %d attempts: %s (0x%x)",
             max_attempts, esp_err_to_name(ret), ret);
    st7735_bus_unlock();
    return ret;
}

esp_err_t sd_card_info(uint64_t *total_bytes, uint64_t *free_bytes)
{
    uint64_t total = 0, free_space = 0;
    st7735_bus_lock();
    esp_err_t ret = esp_vfs_fat_info(SD_MOUNT_POINT, &total, &free_space);
    st7735_bus_unlock();
    if (ret == ESP_OK) {
        if (total_bytes != NULL) {
            *total_bytes = total;
        }
        if (free_bytes != NULL) {
            *free_bytes = free_space;
        }
    }
    return ret;
}

int rom_list_scan(rom_list_t *list)
{
    if (list == NULL) {
        return -1;
    }
    memset(list, 0, sizeof(*list));

    st7735_bus_lock();
    (void)mkdir(SD_MOUNT_POINT "/roms", 0775);
    (void)mkdir(SD_MOUNT_POINT "/saves", 0775);

    const char *dir_path = SD_MOUNT_POINT "/roms";
    DIR *dir = opendir(dir_path);
    if (dir == NULL) {
        ESP_LOGE(TAG, "cannot open %s", dir_path);
        st7735_bus_unlock();
        return -1;
    }

    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        if (!has_suffix_ci(de->d_name, ".gba")) {
            continue;
        }

        char full[320];
        snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
        struct stat st;
        uint32_t size = 0;
        if (stat(full, &st) == 0) {
            size = (uint32_t)st.st_size;
        }

        list->total_gba++;
        if (list->count < MAX_ROMS) {
            rom_entry_t *e = &list->items[list->count++];
            snprintf(e->name, sizeof(e->name), "%s", de->d_name);
            e->size = size;
        }
    }
    closedir(dir);
    st7735_bus_unlock();

    qsort(list->items, (size_t)list->count, sizeof(list->items[0]), rom_compare);

    ESP_LOGI(TAG, "%s: %d .gba file(s) (%d stored), sorted:",
             dir_path, list->total_gba, list->count);
    for (int i = 0; i < list->count; i++) {
        ESP_LOGI(TAG, "  [%d] %s (%lu bytes)", i,
                 list->items[i].name, (unsigned long)list->items[i].size);
    }
    if (list->total_gba > list->count) {
        ESP_LOGW(TAG, "only first %d ROMs shown", MAX_ROMS);
    }
    return list->count;
}
