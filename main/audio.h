#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Emulated GBA audio output rate: 800 stereo samples per GBA frame at the
 * exact 59.7275 Hz GBA refresh. The core resamples its sound mix to this rate
 * and the main loop paces emulation on the same sample count; the I2S output
 * runs at the same rate so audio stays in sync without a resampler. */
#define AUDIO_SAMPLE_RATE 47782

/* Initialise the selected audio output (no-op when audio is disabled).
 * Safe to call more than once; failure is logged and leaves audio silent. */
void audio_init(void);

/* Queue interleaved stereo int16 samples from the GBA audio callback. */
void audio_write_samples(const int16_t *samples, size_t count);

/* True when an audio output device was selected at build time. */
bool audio_hardware_available(void);

/* Runtime audio enable switch, persisted in NVS. Disabled by default.
 * No I2S output is started and volume changes are ignored while disabled. */
bool audio_is_enabled(void);
void audio_set_enabled(bool enabled);

/* Volume is 0-100 and persisted in NVS. Adjustments only apply while audio
 * is enabled and an audio output device is available. */
int audio_get_volume(void);
void audio_set_volume(int percent);
void audio_adjust_volume(int delta);

#ifdef __cplusplus
}
#endif
