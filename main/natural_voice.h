#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    float input_f0_hz;
    float voicing_confidence;
    bool voiced; /* Period tracking, including a brief hold; confidence is current. */
    uint32_t last_us;
    uint32_t max_us;
} natural_voice_stats_t;

/* Call before USB starts, or from the sole audio task. */
void natural_voice_reset(void);

/* Mono 48 kHz. Pitch -24..24 and formant -6..6 semitones, in 0.1 steps.
 * Enabled audio has a fixed 1920-sample (40 ms) delay. Periodic speech uses
 * cycle-correlation-synchronous overlap-add. Low-confidence/unvoiced audio uses
 * the equally delayed source. Engine toggles fade over 10 ms, voicing over 20 ms.
 * Disabled audio settles to exact immediate PCM bypass. No dynamic allocation.
 */
void natural_voice_process(int16_t *samples, size_t count, float pitch,
                            float formant, bool enabled);

/* Read from the same audio task and copy into the application's status snapshot. */
natural_voice_stats_t natural_voice_get_stats(void);
