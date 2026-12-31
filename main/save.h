#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Load /sdcard/saves/<rom>.sav into libretro_save_buf (if present) and arm
 * the periodic dirty check. Call after emuInit(), before the first frame. */
void saveInit(const char *romName);

/* Call once per emulated frame; checksums the save buffer every few seconds
 * and flushes to SD once a change has settled. */
void saveTick(void);

/* Write the buffer out now (temp file + rename). Returns success. */
bool saveFlush(void);

/* Save-state slots under /sdcard/states/<rom>.slot1..SAVE_STATE_SLOTS. */
#define SAVE_STATE_SLOTS 5

/* Set up slot paths for the current ROM. Call after libretro_save_buf is
 * allocated and the ROM is mapped. */
void saveStateInit(const char *romName);

/* True if the slot file exists (does not fully validate its contents). */
bool saveStateExists(int slot);

/* Snapshot the full core machine into a slot. The caller must pause
 * emulation and wait for the renderer worker to go idle first. */
bool saveStateSave(int slot, char *err, size_t errLen);

/* Validate and restore a slot. The caller must pause emulation and wait for
 * the renderer worker to go idle first. */
bool saveStateLoad(int slot, char *err, size_t errLen);

#ifdef __cplusplus
}
#endif
