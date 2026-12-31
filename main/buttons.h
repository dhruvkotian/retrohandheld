#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BTN_UP = 0,
    BTN_DOWN,
    BTN_LEFT,
    BTN_RIGHT,
    BTN_A,
    BTN_B,
    BTN_SELECT,
    BTN_START,
    BTN_L,
    BTN_R,
    BTN_COUNT,
} button_id_t;

// Configure all button GPIOs as inputs with internal pull-ups.
void buttons_init(void);

// Call periodically (every ~5-10 ms).  Returns the button that just made a
// debounced press transition, or BTN_COUNT when nothing new was pressed.
button_id_t buttons_scan(void);

// True while a button is held down (debounced).
bool button_is_down(button_id_t id);

const char *button_name(button_id_t id);

#ifdef __cplusplus
}
#endif
