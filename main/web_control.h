#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "mic_processing.h"
#include "natural_voice.h"
#include "voice_effect.h"

typedef struct {
    voice_mode_t mode;
    float gain;
    bool muted;
    float pitch_semitones;
    float robot_mix;
    int tone_mode;
    float echo_mix;
    float tremolo_mix;
    float formant_semitones;
    bool natural_voice;
    mic_processing_config_t processing;
    uint32_t revision;
} voice_settings_t;

typedef struct {
    float peak;
    bool clipped;
    bool capture_error;
    mic_processing_stats_t processing;
    float limiter_gain_db;
    uint32_t dsp_us;
    float usb_dbfs;
    natural_voice_stats_t natural;
} voice_audio_report_t;

/* Restore persisted settings before the USB audio callback can run. */
esp_err_t web_control_init_settings(void);

/* Start a station connection. The HTTP server starts after DHCP assigns an IP. */
esp_err_t web_control_start(void);

/* Audio-task access uses short critical sections and performs no allocation. */
voice_settings_t web_control_get_settings(void);
void web_control_report_audio(const voice_settings_t *settings,
                              const voice_audio_report_t *report);
