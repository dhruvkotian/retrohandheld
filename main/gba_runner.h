#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "st7735.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*gba_progress_cb_t)(const char *label, int pct, void *ctx);

/* Allocate the GBA core's pixel buffer early (internal DMA-capable RAM). */
bool gba_runner_alloc_pix(void);

/* Reserve the internal DMA band used for direct scanline presentation before
 * SD/FATFS allocations fragment internal RAM. Safe to call more than once. */
void gba_runner_reserve_video(void);

/* Pack the selected ROM if needed, map it, initialise the core and run the
 * emulator until reset/exit. Returns only if setup fails, filling err. */
bool gba_runner_run(st7735_t *disp, const char *rom_name,
                    gba_progress_cb_t cb, void *ctx,
                    char *err, size_t err_len);

#ifdef __cplusplus
}
#endif
