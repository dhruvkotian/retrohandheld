#pragma once

#include <stdint.h>
#include "esp_err.h"
#include "sdmmc_cmd.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_ROMS 64

typedef struct {
    char name[128];
    uint32_t size;
    uint8_t from_flash;
} rom_entry_t;

typedef struct {
    rom_entry_t items[MAX_ROMS];
    int count;
    int total_gba;
} rom_list_t;

// Mount the microSD card at SD_MOUNT_POINT, retrying a few times because
// breadboard connections can be marginal.  Prints card info on success.
esp_err_t sd_card_mount(sdmmc_card_t **out_card);

// True once the FAT filesystem has been mounted successfully.
bool sd_card_is_mounted(void);

// Get total/free size of the mounted filesystem in bytes.
esp_err_t sd_card_info(uint64_t *total_bytes, uint64_t *free_bytes);

// Scan SD_MOUNT_POINT "/roms" for *.gba files (case-insensitive) and sort
// them alphabetically.  Returns the number of entries stored (0..MAX_ROMS),
// or -1 if the directory cannot be opened.
int rom_list_scan(rom_list_t *list);

#ifdef __cplusplus
}
#endif
