#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MIC_PROCESSING_BLOCK_SAMPLES 480U

enum {
    MIC_PROCESSING_AGC_TARGET_MIN_DBFS = -36,
    MIC_PROCESSING_AGC_TARGET_MAX_DBFS = -12,
    MIC_PROCESSING_AGC_MAX_GAIN_MIN_DB = 0,
    MIC_PROCESSING_AGC_MAX_GAIN_MAX_DB = 24,
    MIC_PROCESSING_NOISE_THRESHOLD_MIN_DBFS = -72,
    MIC_PROCESSING_NOISE_THRESHOLD_MAX_DBFS = -30,
    MIC_PROCESSING_NOISE_ATTENUATION_MIN_DB = 0,
    MIC_PROCESSING_NOISE_ATTENUATION_MAX_DB = 24,
};

typedef struct {
    bool agc_enabled;
    bool noise_enabled;
    int agc_target_dbfs;
    int agc_max_gain_db;
    int noise_threshold_dbfs;
    int noise_attenuation_db;
} mic_processing_config_t;

#define MIC_PROCESSING_DEFAULTS { \
    .agc_enabled = false, .noise_enabled = false, \
    .agc_target_dbfs = -22, .agc_max_gain_db = 12, \
    .noise_threshold_dbfs = -48, .noise_attenuation_db = 12, \
}

typedef struct {
    float input_dbfs;
    float filtered_dbfs;
    float output_dbfs;
    float agc_gain_db;
    float noise_gain_db;
    uint32_t last_us;
    uint32_t max_us;
} mic_processing_stats_t;

/* Call all functions from the same audio task. Reset preserves the configuration. */
void mic_processing_reset(void);
/* Apply validated values. Identical settings preserve state. Toggles fade smoothly. */
void mic_processing_set(const mic_processing_config_t *config);
/* Process 1..480 mono 48 kHz samples before manual gain and voice effects. */
void mic_processing_run(int16_t *samples, size_t frames);
mic_processing_stats_t mic_processing_get_stats(void);
