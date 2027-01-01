#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "st7735.h"
#include "core_package.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*core_progress_cb_t)(const char *label, int pct, void *ctx);

/* Load an installed external core from PSRAM, load the ROM from
 * /sdcard/roms/<rom_name>, and run it with the touch-driven host menu.
 * Returns false with err filled when setup fails; returns true after the
 * user exits back to the launcher. */
bool core_runtime_run(st7735_t *disp, const core_entry_t *core,
                      const char *rom_name,
                      core_progress_cb_t cb, void *ctx,
                      char *err, size_t err_len);

/* Per-core in-game touch control preference (NVS). */
bool core_runtime_touch_get(const char *core_id);
void core_runtime_touch_set(const char *core_id, bool enabled);

#ifdef __cplusplus
}
#endif
