#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QR_V2_MODULES 25

/* Encode a short ASCII/UTF-8 string (up to 32 bytes) as a Version 2-L QR
 * symbol (25x25 modules, byte mode, mask 0). modules[y][x] is 1 for a dark
 * module and 0 for a light module; the caller draws the quiet zone. */
bool qr_encode_v2l(const char *text, uint8_t modules[QR_V2_MODULES][QR_V2_MODULES]);

#ifdef __cplusplus
}
#endif
