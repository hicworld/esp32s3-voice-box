#pragma once

#include <stddef.h>
#include <stdint.h>

typedef enum {
    VOICE_DRY,
    VOICE_LOW,
    VOICE_HIGH,
    VOICE_CUSTOM,
    VOICE_MODE_COUNT,
} voice_mode_t;

/* Process mono 48 kHz PCM in place. Call from one audio task. */
void voice_effect_process(int16_t *samples, size_t count, voice_mode_t mode);

typedef enum {
    VOICE_TONE_NATURAL,
    VOICE_TONE_WARM,
    VOICE_TONE_BRIGHT,
    VOICE_TONE_RADIO,
    VOICE_TONE_THIN,
    VOICE_TONE_COUNT,
} voice_tone_t;

/* Clear histories before starting audio, or from the sole audio task. */
void voice_effect_reset(void);

/* Pitch is limited to -24..+24 semitones in 0.1-semitone steps.
 * robot_mix blends a 90 Hz ring modulator, from 0 (off) to 1 (full).
 * This compatible entry point sets tone, echo and tremolo to zero.
 */
void voice_effect_process_tuned(int16_t *samples, size_t count,
                                float semitones, float robot_mix);

/* Full mono 48 kHz chain. All controls transition over 10 ms.
 * tone_mode selects voice_tone_t. Echo has a 300 ms delay, 0.25 feedback and
 * a normalized wet/dry mix of 0..0.65. Tremolo is 5 Hz with depth 0..0.35.
 * Natural tone with every other control zero settles to exact PCM bypass.
 * Call processing functions from one audio task. No allocation is performed.
 */
void voice_effect_process_full(int16_t *samples, size_t count, float semitones,
                               float robot_mix, int tone_mode, float echo_mix,
                               float tremolo_mix);
