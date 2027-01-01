#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdmmc_cmd.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_ROMS 64

typedef struct {
    char name[128];
    char ext[8];       /* lowercase extension including dot, e.g. ".gbc" */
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
// Any stale mount is unmounted first so a failed/marginal card can be retried.
esp_err_t sd_card_mount(sdmmc_card_t **out_card);

// True once the FAT filesystem has been mounted successfully and no I/O fault
// has invalidated the mount.
bool sd_card_is_mounted(void);

// Last mount/I/O error (ESP_OK while healthy).
esp_err_t sd_card_last_error(void);

// Verify that a mounted card still answers CMD13. If not, the card is
// unmounted and marked unavailable so the UI can show the SD error screen and
// allow a clean remount. Returns false if the card was lost (or was not
// mounted).
bool sd_card_check_alive(void);

// Called after a file/directory operation fails. Probes the card; if it no
// longer responds, unmounts it and records the failure so subsequent checks
// report the card as missing instead of retrying a dead VFS mount forever.
// Safe to call even if the card still responds (mount is kept on transient
// errors such as a missing file or a full card).
void sd_card_note_io_failure(const char *reason);

// Get total/free size of the mounted filesystem in bytes. Does not unmount
// on failure so callers can avoid probing while a file is open; call
// sd_card_note_io_failure() after closing handles if the error persists.
esp_err_t sd_card_info(uint64_t *total_bytes, uint64_t *free_bytes);

// Scan SD_MOUNT_POINT "/roms" for *.gba, *.gb and *.gbc files
// (case-insensitive) and sort them alphabetically. Returns the number of
// entries stored (0..MAX_ROMS), or -1 if the directory cannot be opened.
int rom_list_scan(rom_list_t *list);

#ifdef __cplusplus
}
#endif
