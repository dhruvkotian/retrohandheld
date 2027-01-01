#pragma once

/*
 * Retro Station OS - portable emulator-core ABI (version 1).
 *
 * A core is built as a freestanding, position-independent Xtensa ELF
 * (ET_DYN) and loaded by the launcher into PSRAM. Code executes from the
 * instruction-bus alias of the PSRAM pages; read/write data lives in a
 * separate data-bus alias. The loader patches R_XTENSA_RELATIVE relocations
 * so pointers into code use the instruction alias and pointers into data use
 * the data alias.
 *
 * Cores never call ESP-IDF, newlib or SDK functions directly. All host
 * services are supplied through retro_host_api_t.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RETRO_CORE_ABI_VERSION 1u
#define RETRO_CORE_PACKAGE_SCHEMA 1u

/* Generic input mask returned by retro_host_api_t::input_read(). */
enum {
    RETRO_INPUT_LEFT   = 1u << 0,
    RETRO_INPUT_RIGHT  = 1u << 1,
    RETRO_INPUT_UP     = 1u << 2,
    RETRO_INPUT_DOWN   = 1u << 3,
    RETRO_INPUT_A      = 1u << 4,
    RETRO_INPUT_B      = 1u << 5,
    RETRO_INPUT_SELECT = 1u << 6,
    RETRO_INPUT_START  = 1u << 7,
    RETRO_INPUT_L      = 1u << 8,
    RETRO_INPUT_R      = 1u << 9,
};

enum {
    RETRO_LOG_ERROR = 0,
    RETRO_LOG_WARN  = 1,
    RETRO_LOG_INFO  = 2,
    RETRO_LOG_DEBUG = 3,
};

typedef struct retro_host_api {
    uint32_t abi_version;
    uint32_t struct_size;
    void *ctx;

    /* Current ROM image, resident in PSRAM for the lifetime of the core.
     * Cores must not free or modify it. */
    const uint8_t *rom_data;
    uint32_t rom_size;
    /* Basename of the ROM, e.g. "Tetris.gb" (no directory). */
    const char *rom_name;

    void (*log)(void *ctx, int level, const char *message);

    /* Submit one RGB565 frame in host (little-endian) order. The host scales
     * and presents it using the active display profile. */
    void (*video_present)(void *ctx, const uint16_t *pixels,
                          int width, int height, int stride_pixels);

    /* Submit interleaved stereo signed 16-bit audio samples at
     * RETRO_AUDIO_SAMPLE_RATE. May be called zero or more times per frame. */
    void (*audio_submit)(void *ctx, const int16_t *samples, size_t frames);

    /* Current debounced button state (RETRO_INPUT_* mask). The host also
     * handles touch controls and the in-game pause menu. */
    uint32_t (*input_read)(void *ctx);

    /* Battery-save data scoped to the current core and ROM. Names are simple
     * basenames such as "game.sav". Returns number of bytes read (>=0) or -1
     * on error/missing file; save_write returns true on success. */
    int (*save_read)(void *ctx, const char *name, void *buf, size_t max_len);
    bool (*save_write)(void *ctx, const char *name, const void *buf,
                       size_t len);

    /* Called by the host after input/video processing; true means the user
     * chose to exit the game. The core should return from run_frame promptly;
     * the host stops calling run_frame anyway. */
    bool (*exit_requested)(void *ctx);

    /* Abort the current core safely (logs and returns to launcher). */
    void (*fatal)(void *ctx, const char *message);
} retro_host_api_t;

typedef struct retro_core_api {
    uint32_t abi_version;
    uint32_t struct_size;
    const char *id;
    const char *name;
    const char *version;
    uint32_t fps_milli; /* frames per second * 1000, e.g. 59728 */

    bool (*init)(const retro_host_api_t *host);
    void (*deinit)(void);
    void (*run_frame)(void);
} retro_core_api_t;

#define RETRO_AUDIO_SAMPLE_RATE 47782u

/* The single exported entry point of a core ELF. */
typedef const retro_core_api_t *(*retro_core_entry_fn_t)(void);

#ifdef __cplusplus
}
#endif
