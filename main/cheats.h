#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Parse /sdcard/cheats/<rom_base>.cht into the core's cheat engine. Call
 * after CPUReset() (the core reads old RAM values when registering simple
 * write codes) and before the emulation loop starts. */
void cheatsInit(const char *romName);

/* Number of named cheat entries loaded (each may expand to several core
 * code lines). */
int cheatsGroupCount(void);

const char *cheatsGroupName(int index);
bool cheatsGroupEnabled(int index);
void cheatsGroupSetEnabled(int index, bool enabled);

/* Path of the cheat file looked up for the current ROM (for UI hints). */
const char *cheatsFilePath(void);

#ifdef __cplusplus
}
#endif
