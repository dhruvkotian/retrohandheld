#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialise the optional XPT2046 resistive touch controller (bit-banged on
 * its own pins, configured in menuconfig). No-op when touch is disabled. */
void touch_init(void);

/* True when the board has an enabled touch controller. */
bool touch_available(void);

/* Poll the panel. On a touch returns true and fills logical coordinates in
 * the range 0..width-1 / 0..height-1 (logical UI coordinates, not physical
 * panel pixels). */
bool touch_poll(int *x, int *y, int width, int height);

#ifdef __cplusplus
}
#endif
