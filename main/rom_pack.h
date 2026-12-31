#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*rom_progress_cb_t)(const char *label, int pct, void *ctx);

/* Ensure the named .gba from /sdcard/roms is sparse-packed in the flash `rom`
 * partition. If NVS says the same filename + game code + size is already
 * there and its header reads back correctly, this returns immediately. When
 * the SD card is absent, a matching internally installed ROM is accepted. */
bool rom_pack_prepare(const char *rom_name, rom_progress_cb_t cb, void *ctx,
                      char *err, size_t err_len);

/* Streaming packer for WiFi / no-SD uploads. Feed the complete ROM file in
 * arbitrary chunks with rom_pack_writer_write(), then call
 * rom_pack_writer_finish(). On any error call rom_pack_writer_abort() (or
 * finish() with false) to release buffers and invalidate the flash record. */
typedef struct rom_pack_writer rom_pack_writer_t;

rom_pack_writer_t *rom_pack_writer_begin(const char *rom_name,
                                         uint32_t expected_size,
                                         char *err, size_t err_len);
bool rom_pack_writer_write(rom_pack_writer_t *w, const uint8_t *data,
                           size_t len, char *err, size_t err_len);
bool rom_pack_writer_finish(rom_pack_writer_t *w, char *err, size_t err_len);
void rom_pack_writer_abort(rom_pack_writer_t *w);

/* Validate the NVS record and flash header of the currently packed ROM. */
bool rom_flashed_info(char *name, size_t name_len, uint32_t *size_out);

/* Map the packed image as a flat 64KB-page-aligned view. A contiguous data
 * window is reserved through esp_mmu_map() and each virtual page is then
 * pointed at its packed flash slot (aliasing the shared zero page as needed).
 * On success sets *rom_out and *mapped_pages. The mapping stays alive until
 * reboot / rom_unmap_image(). */
bool rom_map_image(const uint8_t **rom_out, uint32_t *mapped_pages,
                   char *err, size_t err_len);

void rom_unmap_image(void);

/* Erase the NVS record marking what is packed in flash. */
void rom_invalidate_flashed(void);

/* Size of the currently recorded ROM in bytes, or 0. */
uint32_t rom_get_flashed_size(void);

#ifdef __cplusplus
}
#endif
