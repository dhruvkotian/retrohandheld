#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCREENSHOT_DIR "/sdcard/screenshots"
#define MAX_SCREENSHOTS 32
#define SCREENSHOT_MAX_WIDTH 480
#define SCREENSHOT_MAX_HEIGHT 320

typedef struct {
    char name[64];
    uint32_t size;
} screenshot_entry_t;

typedef struct {
    screenshot_entry_t items[MAX_SCREENSHOTS];
    int count;
    int total;
} screenshot_list_t;

/* Save a wire-order RGB565 framebuffer (as stored in st7735_t.fb or the
 * direct-video band) as a 24-bit BMP under /sdcard/screenshots. */
bool screenshot_save_bmp(const uint16_t *pixels, int width, int height,
                         char *out_name, size_t out_name_len,
                         char *err, size_t err_len);

/* Scan /sdcard/screenshots for .bmp files, newest first. Returns the number
 * stored (0..MAX_SCREENSHOTS) or -1 if the SD card is not mounted or the
 * directory cannot be read. */
int screenshot_scan(screenshot_list_t *list);

/* Decode an uncompressed 24-bit BMP from /sdcard/screenshots into host-order
 * RGB565 pixels. Returns false and fills err on failure. */
bool screenshot_load_bmp(const char *name, uint16_t *out, int max_w, int max_h,
                         int *out_w, int *out_h, char *err, size_t err_len);

#ifdef __cplusplus
}
#endif
