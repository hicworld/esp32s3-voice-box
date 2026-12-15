#pragma once

#include <stddef.h>
#include <stdint.h>

/* Two cascaded 30 Hz high-pass sections for mono 48 kHz microphone PCM.
 * Call reset once at capture initialization, then run from the sole audio task.
 * Keep this state across profile changes, independently of noise gate and AGC.
 * The first input sample initializes the DC estimate and produces zero output.
 */
void mic_dc_filter_reset(void);
void mic_dc_filter_run(int16_t *samples, size_t count);
