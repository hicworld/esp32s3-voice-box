#include "natural_voice.h"

#include <math.h>
#include <string.h>

#include "esp_timer.h"

enum {
    RATE = 48000,
    BLOCK = 480,
    LATENCY = 1920,
    INPUT_SIZE = 8192,
    INPUT_MASK = INPUT_SIZE - 1,
    OLA_SIZE = 4096,
    OLA_MASK = OLA_SIZE - 1,
    ANALYSIS_RATE = 4000,
    DECIMATION = RATE / ANALYSIS_RATE,
    ANALYSIS_SIZE = 256,
    ANALYSIS_MASK = ANALYSIS_SIZE - 1,
    ANALYSIS_WINDOW = 240, /* Same 60 ms physical timebase as the 8 kHz version. */
    DIFFERENCE_WINDOW = 80,
    MIN_LAG = 10, /* 400 Hz at 4 kHz */
    MAX_LAG = 58, /* approximately 70 Hz */
    MAX_PERIOD = DECIMATION * MAX_LAG,
    MAX_GRAIN_HALF = (12 * MAX_PERIOD + 4) / 5, /* ceil(0.60 * 4 * period) */
    MAX_SOURCE_HALF = (3 * MAX_GRAIN_HALF + 1) / 2 + 2, /* formant ratio < 1.5 */
    MARK_REFERENCE_SIZE = 128,
    WINDOW_STEPS = 128,
    ENGINE_FADE = 480,
    VOICING_FADE = 960,
};

#if __STDC_VERSION__ >= 201112L
_Static_assert(OLA_SIZE > 2 * MAX_GRAIN_HALF + 1, "OLA must hold the whole grain");
_Static_assert(INPUT_SIZE >= LATENCY + BLOCK + MAX_PERIOD + MAX_SOURCE_HALF,
               "Input history must hold a grain near the output time");
_Static_assert(INPUT_SIZE >= 2 * MAX_SOURCE_HALF + 2 * MAX_PERIOD,
               "Input history must hold a grain moved back from the newest sample");
#endif

typedef struct {
    int16_t input[INPUT_SIZE];
    float ola[OLA_SIZE];
    float weights[OLA_SIZE];
    float analysis[ANALYSIS_SIZE];
    float difference[MAX_LAG + 1];
    float mark_reference[MARK_REFERENCE_SIZE];
    float window[WINDOW_STEPS + 1];
    uint64_t input_count;
    unsigned analysis_pos;
    unsigned analysis_samples;
    unsigned decimation;
    unsigned analysis_hop;
    float detector_dc_first;
    float detector_dc_second;
    float detector_low_first;
    float detector_low_second;
    float period;
    bool voiced;
    bool wet_voiced;
    unsigned voiced_frames;
    unsigned unvoiced_frames;
    bool tracking;
    int64_t source_mark;
    int64_t next_center;
    float center_fraction;
    float voiced_wet;
    float engine_wet;
    float pitch_ratio;
    float formant_ratio;
    float target_pitch;
    float target_formant;
    bool target_enabled;
    float pitch_step;
    float formant_step;
    float engine_step;
    unsigned control_remaining;
    natural_voice_stats_t stats;
} natural_state_t;

static natural_state_t state;
static bool initialized;

void natural_voice_reset(void)
{
    memset(&state, 0, sizeof(state));
    state.pitch_ratio = state.formant_ratio = 1.0f;
    for (unsigned i = 0; i <= WINDOW_STEPS; ++i) {
        state.window[i] = 0.5f + 0.5f * cosf(3.14159265359f * i / WINDOW_STEPS);
    }
    initialized = true;
}

static float canonical_control(float value, float limit)
{
    if (!isfinite(value)) return 0.0f;
    if (value > limit) value = limit;
    if (value < -limit) value = -limit;
    const int tenths = (int)(value * 10.0f + (value >= 0.0f ? 0.5f : -0.5f));
    return tenths * 0.1f;
}

static float input_sample(int64_t position)
{
    if (position < 0 || (uint64_t)position >= state.input_count ||
        state.input_count - (uint64_t)position > INPUT_SIZE) return 0.0f;
    return state.input[(unsigned)position & INPUT_MASK];
}

static void append_input(const int16_t *samples, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        const float input = samples[i];
        state.input[(unsigned)state.input_count & INPUT_MASK] = samples[i];
        ++state.input_count;
        /* Detector-only 30 Hz high-pass poles reject mic drift even with cleanup off.
         * The original input ring and unvoiced audio remain completely untouched.
         */
        state.detector_dc_first += 0.003919290272f * (input - state.detector_dc_first);
        const float high_first = input - state.detector_dc_first;
        state.detector_dc_second += 0.003919290272f * (high_first - state.detector_dc_second);
        const float detector_input = high_first - state.detector_dc_second;
        /* Two low-pass poles reduce formant harmonics before decimation. */
        state.detector_low_first += 0.087557113599f * (detector_input - state.detector_low_first);
        state.detector_low_second += 0.087557113599f *
                                     (state.detector_low_first - state.detector_low_second);
        if (++state.decimation == DECIMATION) {
            state.decimation = 0;
            state.analysis[state.analysis_pos] = state.detector_low_second;
            state.analysis_pos = (state.analysis_pos + 1) & ANALYSIS_MASK;
            if (state.analysis_samples < ANALYSIS_SIZE) ++state.analysis_samples;
        }
    }
    state.analysis_hop += count;
}

static void analyse_pitch(void)
{
    if (state.analysis_samples < ANALYSIS_WINDOW) return;
    const unsigned base = (state.analysis_pos - ANALYSIS_WINDOW) & ANALYSIS_MASK;
    float energy = 0.0f;
    for (unsigned i = 0; i < DIFFERENCE_WINDOW; ++i) {
        const float sample = state.analysis[(base + i) & ANALYSIS_MASK];
        energy += sample * sample;
    }
    float confidence = 0.0f;
    float period = 0.0f;
    if (energy > DIFFERENCE_WINDOW * 1073.742f) { /* -60 dBFS RMS */
        float cumulative = 0.0f;
        state.difference[0] = 1.0f;
        for (unsigned lag = 1; lag <= MAX_LAG; ++lag) {
            float difference = 0.0f;
            for (unsigned i = 0; i < DIFFERENCE_WINDOW; ++i) {
                const float delta = state.analysis[(base + i) & ANALYSIS_MASK] -
                                    state.analysis[(base + i + lag) & ANALYSIS_MASK];
                difference += delta * delta;
            }
            cumulative += difference;
            state.difference[lag] = cumulative > 0.0f ? difference * lag / cumulative : 1.0f;
        }
        unsigned best = MIN_LAG;
        for (unsigned lag = MIN_LAG; lag < MAX_LAG; ++lag) {
            if (state.difference[lag] < state.difference[best]) best = lag;
            if (state.difference[lag] < 0.18f &&
                state.difference[lag] <= state.difference[lag + 1]) {
                best = lag;
                break;
            }
        }
        confidence = fmaxf(0.0f, 1.0f - state.difference[best]);
        if (confidence >= 0.80f) {
            float refinement = 0.0f;
            if (best > MIN_LAG && best < MAX_LAG) {
                const float left = state.difference[best - 1];
                const float center = state.difference[best];
                const float right = state.difference[best + 1];
                const float curvature = left - 2.0f * center + right;
                if (curvature > 0.000001f) {
                    refinement = 0.5f * (left - right) / curvature;
                    refinement = fminf(0.5f, fmaxf(-0.5f, refinement));
                }
            }
            period = DECIMATION * (best + refinement);
        }
    }
    if (period > 0.0f) {
        state.unvoiced_frames = 0;
        if (state.voiced_frames < 2) ++state.voiced_frames;
        if (!state.voiced) state.period = period;
        else {
            /* Reject single-frame pitch jolts without freezing normal intonation. */
            const float maximum_change = 0.06f * state.period;
            const float change = 0.35f * (period - state.period);
            state.period += fminf(maximum_change, fmaxf(-maximum_change, change));
        }
        if (state.voiced_frames >= 2) state.voiced = state.wet_voiced = true;
    } else {
        state.voiced_frames = 0;
        /* Only retain the last trusted period briefly. No weak new F0 is accepted. */
        const unsigned hold = energy > DIFFERENCE_WINDOW * 1073.742f ? 4 : 2;
        ++state.unvoiced_frames;
        if (state.unvoiced_frames >= 2) state.wet_voiced = false;
        if (state.unvoiced_frames >= hold) {
            state.voiced = false;
            state.tracking = false;
        }
    }
    state.stats.input_f0_hz = state.voiced ? RATE / state.period :
                             (period > 0.0f ? RATE / period : 0.0f);
    state.stats.voicing_confidence = confidence;
    state.stats.voiced = state.voiced;
}

static int64_t find_peak(int64_t center, float radius)
{
    const int distance = (int)radius;
    int64_t best = center;
    float maximum = input_sample(center);
    for (int offset = -distance; offset <= distance; ++offset) {
        const int64_t position = center + offset;
        const float sample = input_sample(position);
        if (sample > maximum) {
            maximum = sample;
            best = position;
        }
    }
    return best;
}

static float mark_similarity(int64_t candidate, int half_width, unsigned count)
{
    float sum = 0.0f;
    float energy = 0.0f;
    float covariance = 0.0f;
    unsigned index = 0;
    for (int offset = -half_width; offset <= half_width; offset += 4) {
        const float sample = input_sample(candidate + offset);
        sum += sample;
        energy += sample * sample;
        covariance += state.mark_reference[index++] * sample;
    }
    const float variance = energy - sum * sum / count;
    return covariance > 0.0f && variance > 1.0f ? covariance * covariance / variance : 0.0f;
}

static int64_t matched_mark(int64_t previous, int64_t predicted)
{
    const int half_width = (int)(0.35f * state.period);
    const int radius = (int)(0.15f * state.period);
    unsigned count = 0;
    float mean = 0.0f;
    for (int offset = -half_width; offset <= half_width; offset += 4) {
        const float sample = input_sample(previous + offset);
        state.mark_reference[count++] = sample;
        mean += sample;
    }
    mean /= count;
    float reference_energy = 0.0f;
    for (unsigned i = 0; i < count; ++i) {
        state.mark_reference[i] -= mean;
        reference_energy += state.mark_reference[i] * state.mark_reference[i];
    }
    if (reference_energy < 1.0f) return predicted;
    int best_offset = 0;
    float best_score = mark_similarity(predicted, half_width, count);
    for (int offset = -radius; offset <= radius; offset += 4) {
        const float score = mark_similarity(predicted + offset, half_width, count) *
                            (1.0f - 0.02f * offset * offset / (radius * radius));
        if (score > best_score) {
            best_score = score;
            best_offset = offset;
        }
    }
    const int coarse = best_offset;
    for (int offset = coarse - 3; offset <= coarse + 3; ++offset) {
        if (offset < -radius || offset > radius) continue;
        const float score = mark_similarity(predicted + offset, half_width, count) *
                            (1.0f - 0.02f * offset * offset / (radius * radius));
        if (score > best_score) {
            best_score = score;
            best_offset = offset;
        }
    }
    /* Poor waveform similarity keeps the predicted phase instead of hopping peaks. */
    return best_score >= 0.25f * reference_energy ? predicted + best_offset : predicted;
}

static void add_grain(int64_t output_time, float half_width)
{
    const int64_t center = state.next_center;
    const float fraction = state.center_fraction;
    const float offset = (float)(center - state.source_mark) + fraction;
    const int periods = (int)(offset / state.period + (offset >= 0.0f ? 0.5f : -0.5f));
    if (periods != 0) {
        const int64_t predicted = state.source_mark + (int64_t)(periods * state.period);
        state.source_mark = matched_mark(state.source_mark, predicted);
    }
    /* A wide grain can extend beyond the available input. Move its source
     * center back by whole periods, including room for the correlation search.
     */
    const int source_half = (int)(half_width * state.formant_ratio) + 2;
    const int64_t missing = state.source_mark + source_half - (int64_t)state.input_count;
    if (missing >= 0) {
        const int radius = (int)(0.15f * state.period);
        const int periods_back = (int)(((float)missing + radius) / state.period) + 1;
        state.source_mark = matched_mark(state.source_mark,
                                         state.source_mark - (int64_t)(periods_back * state.period));
    }

    /* Check the whole source window once. During startup, missing samples
     * still use input_sample's zero padding rather than wrapping old data.
     */
    const int64_t first_source = state.source_mark - source_half;
    const bool source_ready = first_source >= 0 &&
                              state.input_count - (uint64_t)first_source <= INPUT_SIZE &&
                              state.source_mark + source_half <= (int64_t)state.input_count;
    const unsigned source_index = (unsigned)state.source_mark;
    const float inverse_width = 1.0f / half_width;
    int64_t first = center - (int64_t)half_width;
    const int64_t last = center + (int64_t)half_width + 1;
    if (first < output_time) first = output_time;
    for (int64_t position = first; position <= last; ++position) {
        const float local = (float)(position - center) - fraction;
        const float window_position = fabsf(local) * inverse_width * WINDOW_STEPS;
        if (window_position >= WINDOW_STEPS) continue;
        const unsigned index = (unsigned)window_position;
        const float blend = window_position - index;
        const float weight = state.window[index] +
                             blend * (state.window[index + 1] - state.window[index]);
        const float source_offset = local * state.formant_ratio;
        int whole = (int)source_offset;
        if (source_offset < whole) --whole;
        const float source_fraction = source_offset - whole;
        float earlier, later;
        if (source_ready) {
            const unsigned index = (source_index + (unsigned)whole) & INPUT_MASK;
            earlier = state.input[index];
            later = state.input[(index + 1) & INPUT_MASK];
        } else {
            earlier = input_sample(state.source_mark + whole);
            later = input_sample(state.source_mark + whole + 1);
        }
        const float sample = earlier + source_fraction * (later - earlier);
        const unsigned destination = (unsigned)position & OLA_MASK;
        state.ola[destination] += weight * sample;
        state.weights[destination] += weight;
    }
}

static float synthesize(int64_t time, float dry)
{
    const bool shifted = state.pitch_ratio != 1.0f || state.formant_ratio != 1.0f;
    if (state.voiced && shifted) {
        const float spacing = state.period / state.pitch_ratio;
        /* Keep adjacent windows overlapping at low pitch. At high pitch, cap
         * the overlap at the old range's worst-case cost (about 4.8 windows).
         */
        const float maximum_width = 2.4f * spacing;
        const float desired_width = state.period / state.formant_ratio;
        const float capped_width = desired_width < maximum_width ? desired_width : maximum_width;
        const float half_width = fmaxf(capped_width, 0.60f * spacing);
        if (!state.tracking) {
            memset(state.ola, 0, sizeof(state.ola));
            memset(state.weights, 0, sizeof(state.weights));
            state.next_center = time;
            state.center_fraction = 0.0f;
            state.source_mark = find_peak(time, 0.5f * state.period);
            state.tracking = true;
        }
        /* A fast shift from sparse to dense grains can leave the next center
         * too far ahead. Start its new window here and let the old tail decay.
         */
        if ((float)(state.next_center - time) + state.center_fraction > 2.0f * (half_width + spacing)) {
            state.next_center = time + (int64_t)half_width;
            state.center_fraction = half_width - (int64_t)half_width;
        }
        while ((float)(state.next_center - time) + state.center_fraction <= half_width) {
            add_grain(time, half_width);
            const float next = state.center_fraction + spacing;
            const int advance = (int)next;
            state.next_center += advance;
            state.center_fraction = next - advance;
        }
    } else if (!shifted) {
        /* Reacquire at the current time when leaving a long zero-effect interval. */
        state.tracking = false;
    }
    /* A single missing estimate can be a vowel glitch. After two misses return
     * toward dry on the original 20 ms schedule, while retaining the source
     * marks a little longer. That avoids reinitializing phase on recovery and
     * does not extend periodic processing over a following consonant.
     */
    const float target = state.wet_voiced && shifted ? 1.0f : 0.0f;
    const float fade_step = 1.0f / VOICING_FADE;
    if (state.voiced_wet < target) state.voiced_wet = fminf(target, state.voiced_wet + fade_step);
    if (state.voiced_wet > target) state.voiced_wet = fmaxf(target, state.voiced_wet - fade_step);
    const unsigned index = (unsigned)time & OLA_MASK;
    const float pitched = state.weights[index] > 0.01f ? state.ola[index] / state.weights[index] : dry;
    state.ola[index] = state.weights[index] = 0.0f;
    return dry + state.voiced_wet * (pitched - dry);
}

void natural_voice_process(int16_t *samples, size_t count, float pitch,
                            float formant, bool enabled)
{
    if (samples == NULL || count == 0) return;
    if (!initialized) natural_voice_reset();
    const int64_t started = esp_timer_get_time();
    pitch = canonical_control(pitch, 24.0f);
    formant = canonical_control(formant, 6.0f);
    if (pitch != state.target_pitch || formant != state.target_formant ||
        enabled != state.target_enabled) {
        if (enabled && !state.target_enabled) {
            state.voiced = state.wet_voiced = state.tracking = false;
            state.voiced_frames = state.unvoiced_frames = 0;
            state.voiced_wet = 0.0f;
        }
        state.target_pitch = pitch;
        state.target_formant = formant;
        state.target_enabled = enabled;
        state.pitch_step = (powf(2.0f, pitch / 12.0f) - state.pitch_ratio) / ENGINE_FADE;
        state.formant_step = (powf(2.0f, formant / 12.0f) - state.formant_ratio) / ENGINE_FADE;
        state.engine_step = ((enabled ? 1.0f : 0.0f) - state.engine_wet) / ENGINE_FADE;
        state.control_remaining = ENGINE_FADE;
    }
    for (size_t offset = 0; offset < count; offset += BLOCK) {
        const size_t frames = count - offset < BLOCK ? count - offset : BLOCK;
        const uint64_t block_start = state.input_count;
        append_input(samples + offset, frames);
        if ((enabled || state.engine_wet > 0.0f) && state.analysis_hop >= BLOCK) {
            state.analysis_hop %= BLOCK;
            analyse_pitch();
        }
        if (!enabled && state.engine_wet == 0.0f && state.control_remaining == 0) {
            state.analysis_hop %= BLOCK;
            state.stats.input_f0_hz = state.stats.voicing_confidence = 0.0f;
            state.stats.voiced = false;
            continue;
        }
        for (size_t i = 0; i < frames; ++i) {
            if (state.control_remaining > 0) {
                state.pitch_ratio += state.pitch_step;
                state.formant_ratio += state.formant_step;
                state.engine_wet += state.engine_step;
                if (--state.control_remaining == 0) {
                    state.pitch_ratio = powf(2.0f, state.target_pitch / 12.0f);
                    state.formant_ratio = powf(2.0f, state.target_formant / 12.0f);
                    state.engine_wet = state.target_enabled ? 1.0f : 0.0f;
                }
            }
            const int64_t time = (int64_t)(block_start + i) - LATENCY;
            const float dry = input_sample(time);
            const float shifted = time >= 0 ? synthesize(time, dry) : 0.0f;
            float output = samples[offset + i] + state.engine_wet * (shifted - samples[offset + i]);
            if (output > INT16_MAX) output = INT16_MAX;
            if (output < INT16_MIN) output = INT16_MIN;
            samples[offset + i] = (int16_t)output;
        }
    }
    state.stats.last_us = (uint32_t)(esp_timer_get_time() - started);
    if (state.stats.last_us > state.stats.max_us) state.stats.max_us = state.stats.last_us;
}

natural_voice_stats_t natural_voice_get_stats(void)
{
    return state.stats;
}
