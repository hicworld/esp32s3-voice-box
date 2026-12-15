#include "mic_processing.h"

#include <math.h>

#include "esp_timer.h"

#define PCM_FULL_SCALE 32768.0f
#define METER_MIN_DBFS (-96.0f)
#define AGC_MIN_GAIN 0.12589f      /* -18 dB */
#define AGC_PEAK_CEILING 29204.0f /* -1 dBFS */
#define AGC_QUIET_FLOOR 41.25f    /* -58 dBFS RMS */
#define HP_COEFFICIENT 0.989637f  /* 80 Hz at 48 kHz */
#define HP_FADE_SAMPLES 480U     /* 10 ms at 48 kHz */

typedef struct {
    bool configured;
    mic_processing_config_t config;
    mic_processing_stats_t stats;
    float target_rms;
    float max_gain;
    float noise_threshold;
    float noise_min_gain;
    float agc_gain;
    float noise_gain;
    float previous_input;
    float previous_high_pass;
    float high_pass_wet;
    float high_pass_wet_step;
    size_t high_pass_fade_remaining;
    bool high_pass_reset_pending;
    float filtered[MIC_PROCESSING_BLOCK_SAMPLES];
} mic_processing_state_t;

static mic_processing_state_t s_dsp;

static float linear_gain(int decibels)
{
    return powf(10.0f, (float)decibels * 0.05f);
}

static float rms_dbfs(float energy, size_t frames)
{
    if (energy <= 0.0f) {
        return METER_MIN_DBFS;
    }
    const float relative_power = energy / ((float)frames * PCM_FULL_SCALE * PCM_FULL_SCALE);
    return fmaxf(METER_MIN_DBFS, 10.0f * log10f(relative_power));
}

void mic_processing_set(const mic_processing_config_t *config)
{
    if (config == NULL) {
        return;
    }
    if (s_dsp.configured &&
        s_dsp.config.agc_enabled == config->agc_enabled &&
        s_dsp.config.noise_enabled == config->noise_enabled &&
        s_dsp.config.agc_target_dbfs == config->agc_target_dbfs &&
        s_dsp.config.agc_max_gain_db == config->agc_max_gain_db &&
        s_dsp.config.noise_threshold_dbfs == config->noise_threshold_dbfs &&
        s_dsp.config.noise_attenuation_db == config->noise_attenuation_db) {
        return;
    }
    if (!s_dsp.configured) {
        s_dsp.agc_gain = 1.0f;
        s_dsp.noise_gain = 1.0f;
    }
    if (s_dsp.config.noise_enabled != config->noise_enabled) {
        const float target_wet = config->noise_enabled ? 1.0f : 0.0f;
        s_dsp.high_pass_wet_step = (target_wet - s_dsp.high_pass_wet) / HP_FADE_SAMPLES;
        s_dsp.high_pass_fade_remaining = HP_FADE_SAMPLES;
        if (config->noise_enabled && s_dsp.high_pass_wet == 0.0f) {
            s_dsp.high_pass_reset_pending = true;
        }
    }
    s_dsp.config = *config;
    s_dsp.target_rms = PCM_FULL_SCALE * linear_gain(config->agc_target_dbfs);
    s_dsp.max_gain = linear_gain(config->agc_max_gain_db);
    s_dsp.noise_threshold = PCM_FULL_SCALE * linear_gain(config->noise_threshold_dbfs);
    s_dsp.noise_min_gain = linear_gain(-config->noise_attenuation_db);
    s_dsp.configured = true;
}

mic_processing_stats_t mic_processing_get_stats(void)
{
    return s_dsp.stats;
}

void mic_processing_reset(void)
{
    if (!s_dsp.configured) {
        const mic_processing_config_t defaults = MIC_PROCESSING_DEFAULTS;
        mic_processing_set(&defaults);
    }
    s_dsp.agc_gain = 1.0f;
    s_dsp.noise_gain = 1.0f;
    s_dsp.previous_input = 0.0f;
    s_dsp.previous_high_pass = 0.0f;
    s_dsp.high_pass_wet = s_dsp.config.noise_enabled ? 1.0f : 0.0f;
    s_dsp.high_pass_wet_step = 0.0f;
    s_dsp.high_pass_fade_remaining = 0;
    s_dsp.high_pass_reset_pending = s_dsp.config.noise_enabled;
    s_dsp.stats = (mic_processing_stats_t) {
        .input_dbfs = METER_MIN_DBFS,
        .filtered_dbfs = METER_MIN_DBFS,
        .output_dbfs = METER_MIN_DBFS,
    };
}

/* A 6 dB knee blends the transition from quiet to active. */
static float activity(float rms, float threshold)
{
    const float quiet = threshold * 0.707946f;
    const float active = threshold * 1.412538f;
    return fminf(1.0f, fmaxf(0.0f, (rms - quiet) / (active - quiet)));
}

static float desired_agc(float rms, float activity_weight)
{
    const float ideal_gain = s_dsp.target_rms / fmaxf(rms, 1.0f);
    const float limited_gain = fminf(s_dsp.max_gain, fmaxf(AGC_MIN_GAIN, ideal_gain));
    /* Prevent gain from rising on quiet floors when the mic has little signal. */
    return limited_gain > 1.0f ? 1.0f + activity_weight * (limited_gain - 1.0f) : limited_gain;
}

void mic_processing_run(int16_t *samples, size_t frames)
{
    if (samples == NULL || frames == 0 || frames > MIC_PROCESSING_BLOCK_SAMPLES) {
        return;
    }
    if (!s_dsp.configured) {
        mic_processing_reset();
    }
    const bool noise_enabled = s_dsp.config.noise_enabled;
    const bool agc_enabled = s_dsp.config.agc_enabled;
    float raw_energy = 0.0f;
    if (!noise_enabled && !agc_enabled && s_dsp.high_pass_wet == 0.0f &&
        s_dsp.high_pass_fade_remaining == 0 &&
        s_dsp.agc_gain == 1.0f && s_dsp.noise_gain == 1.0f) {
        for (size_t i = 0; i < frames; ++i) {
            const float input = samples[i];
            raw_energy += input * input;
        }
        s_dsp.previous_input = samples[frames - 1];
        s_dsp.stats.input_dbfs = rms_dbfs(raw_energy, frames);
        s_dsp.stats.filtered_dbfs = s_dsp.stats.input_dbfs;
        s_dsp.stats.output_dbfs = s_dsp.stats.input_dbfs;
        s_dsp.stats.agc_gain_db = 0.0f;
        s_dsp.stats.noise_gain_db = 0.0f;
        s_dsp.stats.last_us = 0;
        return;
    }

    const int64_t start_us = esp_timer_get_time();
    float filtered_energy = 0.0f;
    float peak = 0.0f;
    float previous_input = s_dsp.previous_input;
    float high_pass = s_dsp.previous_high_pass;
    const bool filter_running = noise_enabled || s_dsp.high_pass_wet > 0.0f ||
                                s_dsp.high_pass_fade_remaining > 0;
    for (size_t i = 0; i < frames; ++i) {
        const float input = samples[i];
        float filtered = input;
        if (filter_running) {
            if (s_dsp.high_pass_reset_pending) {
                previous_input = input;
                high_pass = 0.0f;
                s_dsp.high_pass_reset_pending = false;
            }
            high_pass = HP_COEFFICIENT * (high_pass + input - previous_input);
            if (s_dsp.high_pass_fade_remaining > 0) {
                s_dsp.high_pass_wet += s_dsp.high_pass_wet_step;
                if (--s_dsp.high_pass_fade_remaining == 0) {
                    s_dsp.high_pass_wet = noise_enabled ? 1.0f : 0.0f;
                }
            }
            filtered = s_dsp.high_pass_wet == 1.0f ? high_pass :
                       input + s_dsp.high_pass_wet * (high_pass - input);
        }
        previous_input = input;
        s_dsp.filtered[i] = filtered;
        raw_energy += input * input;
        filtered_energy += filtered * filtered;
        const float magnitude = fabsf(filtered);
        if (magnitude > peak) peak = magnitude;
    }
    s_dsp.previous_input = previous_input;
    s_dsp.previous_high_pass = fabsf(high_pass) < 0.001f ? 0.0f : high_pass;

    const float rms = sqrtf(filtered_energy / (float)frames);
    const float block_scale = (float)frames / MIC_PROCESSING_BLOCK_SAMPLES;
    const float open = activity(rms, noise_enabled ? s_dsp.noise_threshold : AGC_QUIET_FLOOR);
    const float previous_noise_gain = s_dsp.noise_gain;
    if (noise_enabled) {
        const float target = s_dsp.noise_min_gain + open * (1.0f - s_dsp.noise_min_gain);
        /* Open quickly and close slowly to reduce pumping and keep ambience. */
        const float rate = target > previous_noise_gain ? 0.45f : 0.0645f;
        s_dsp.noise_gain += block_scale * rate * (target - previous_noise_gain);
    } else {
        s_dsp.noise_gain = 1.0f;
    }

    float previous_agc_gain = s_dsp.agc_gain;
    if (agc_enabled) {
        const float target = desired_agc(rms, open);
        /* Faster attenuation (~40 ms), slower boost (~300 ms). */
        const float rate = target < previous_agc_gain ? 0.2212f : 0.0328f;
        s_dsp.agc_gain += block_scale * rate * (target - previous_agc_gain);
        /* Cap both ramp endpoints so transients cannot overload the PCM. */
        const float limit = peak > 0.0f ? fminf(s_dsp.max_gain, AGC_PEAK_CEILING / peak)
                                        : s_dsp.max_gain;
        previous_agc_gain = fminf(previous_agc_gain, limit);
        s_dsp.agc_gain = fminf(s_dsp.agc_gain, limit);
    } else {
        s_dsp.agc_gain = 1.0f;
        /* Keep the old boosted endpoint safe while fading back to bypass. */
        if (previous_agc_gain != 1.0f && peak > 0.0f) {
            previous_agc_gain = fminf(previous_agc_gain, AGC_PEAK_CEILING / peak);
        }
    }

    float gain = previous_agc_gain * previous_noise_gain;
    const float target_gain = s_dsp.agc_gain * s_dsp.noise_gain;
    const float gain_step = (target_gain - gain) / (float)frames;
    float output_energy = 0.0f;
    for (size_t i = 0; i < frames; ++i) {
        gain += gain_step;
        float value = s_dsp.filtered[i] * gain;
        if (value > 32767.0f) value = 32767.0f;
        if (value < -32768.0f) value = -32768.0f;
        samples[i] = (int16_t)value;
        const float output = samples[i];
        output_energy += output * output;
    }

    s_dsp.stats.input_dbfs = rms_dbfs(raw_energy, frames);
    s_dsp.stats.filtered_dbfs = rms_dbfs(filtered_energy, frames);
    s_dsp.stats.output_dbfs = rms_dbfs(output_energy, frames);
    s_dsp.stats.agc_gain_db = 20.0f * log10f(s_dsp.agc_gain);
    s_dsp.stats.noise_gain_db = 20.0f * log10f(s_dsp.noise_gain);
    s_dsp.stats.last_us = (uint32_t)(esp_timer_get_time() - start_us);
    if (s_dsp.stats.last_us > s_dsp.stats.max_us) {
        s_dsp.stats.max_us = s_dsp.stats.last_us;
    }
}
