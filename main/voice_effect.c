#include "voice_effect.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

enum {
    HISTORY_SIZE = 2048,
    HISTORY_MASK = HISTORY_SIZE - 1,
    DELAY_RANGE = 1440, /* 30 ms at 48 kHz */
    ECHO_FRAMES = 14400, /* 300 ms at 48 kHz */
    CONTROL_RAMP = 480, /* 10 ms at 48 kHz */
};

typedef struct {
    int16_t history[HISTORY_SIZE];
    int16_t echo[ECHO_FRAMES];
    size_t write_pos;
    size_t echo_pos;
    float pitch_phase;
    float pitch_ratio;
    float pitch_wet;
    float robot_wet;
    float echo_wet;
    float tremolo_wet;
    float target_semitones;
    float target_robot;
    float target_echo;
    float target_tremolo;
    float target_ratio;
    float target_pitch_wet;
    int target_tone;
    float tone_weights[VOICE_TONE_COUNT];
    float tone_steps[VOICE_TONE_COUNT];
    float ratio_step;
    float pitch_wet_step;
    float robot_wet_step;
    float echo_wet_step;
    float tremolo_wet_step;
    unsigned ramp_remaining;
    float carrier_sin;
    float carrier_cos;
    float tremolo_sin;
    float tremolo_cos;
    float low_350;
    float radio_low_350;
    float low_700;
    float low_1800;
    float radio_low_3000_first;
    float radio_low_3000_second;
} effect_state_t;

static effect_state_t state;
static bool initialized;

void voice_effect_reset(void)
{
    memset(&state, 0, sizeof(state));
    state.pitch_ratio = state.target_ratio = 1.0f;
    state.tone_weights[VOICE_TONE_NATURAL] = 1.0f;
    state.carrier_cos = state.tremolo_cos = 1.0f;
    initialized = true;
}

static float read_delay(float delay)
{
    const size_t whole = (size_t)delay;
    const float fraction = delay - (float)whole;
    const size_t pos = (state.write_pos - whole) & HISTORY_MASK;
    const float newer = state.history[pos];
    const float older = state.history[(pos - 1) & HISTORY_MASK];
    return newer + (older - newer) * fraction;
}

static float shifted_sample(void)
{
    const float phase = state.pitch_phase;
    const float other_phase = phase < 0.5f ? phase + 0.5f : phase - 0.5f;
    float first_gain = phase < 0.5f ? 2.0f * phase : 2.0f * (1.0f - phase);
    first_gain = first_gain * first_gain * (3.0f - 2.0f * first_gain);
    const float first = read_delay(2.0f + DELAY_RANGE * phase);
    const float second = read_delay(2.0f + DELAY_RANGE * other_phase);
    return second + (first - second) * first_gain;
}

static float limited_pitch(float semitones)
{
    if (!isfinite(semitones)) return 0.0f;
    if (semitones > 24.0f) semitones = 24.0f;
    if (semitones < -24.0f) semitones = -24.0f;
    const int tenths = (int)(semitones * 10.0f + (semitones >= 0.0f ? 0.5f : -0.5f));
    return (float)tenths * 0.1f;
}

static float limited_mix(float value, float maximum)
{
    if (!isfinite(value) || value < 0.0f) return 0.0f;
    return value > maximum ? maximum : value;
}

static float low_pass(float input, float *memory, float coefficient)
{
    *memory += coefficient * (input - *memory);
    return *memory;
}

static float coloured_sample(float input)
{
    /* Shared one-pole states stay warm in bypass. No filter has a boost shelf. */
    const float thin = input - low_pass(input, &state.low_350, 0.044781236365f);
    const float radio_high = thin - low_pass(thin, &state.radio_low_350, 0.044781236365f);
    const float radio_first = low_pass(radio_high, &state.radio_low_3000_first, 0.324768093344f);
    const float radio = low_pass(radio_first, &state.radio_low_3000_second, 0.324768093344f);
    const float warm = low_pass(input, &state.low_1800, 0.209918717062f);
    const float bright = input - 0.55f * low_pass(input, &state.low_700, 0.087557113599f);
    if (state.tone_weights[VOICE_TONE_NATURAL] == 1.0f) return input;
    return input * state.tone_weights[VOICE_TONE_NATURAL] +
           warm * state.tone_weights[VOICE_TONE_WARM] +
           bright * state.tone_weights[VOICE_TONE_BRIGHT] +
           radio * state.tone_weights[VOICE_TONE_RADIO] +
           thin * state.tone_weights[VOICE_TONE_THIN];
}

static int16_t saturated_pcm(float value)
{
    if (value > INT16_MAX) return INT16_MAX;
    if (value < INT16_MIN) return INT16_MIN;
    return (int16_t)value;
}

static void normalize_oscillator(float *sine, float *cosine)
{
    const float normalization = 1.5f - 0.5f * (*sine * *sine + *cosine * *cosine);
    *sine *= normalization;
    *cosine *= normalization;
}

void voice_effect_process_full(int16_t *samples, size_t count, float semitones,
                               float robot_mix, int tone_mode, float echo_mix,
                               float tremolo_mix)
{
    if (samples == NULL || count == 0) return;
    if (!initialized) voice_effect_reset();
    semitones = limited_pitch(semitones);
    robot_mix = limited_mix(robot_mix, 1.0f);
    echo_mix = limited_mix(echo_mix, 0.65f);
    tremolo_mix = limited_mix(tremolo_mix, 0.35f);
    if (tone_mode < 0 || tone_mode >= VOICE_TONE_COUNT) tone_mode = VOICE_TONE_NATURAL;
    if (semitones != state.target_semitones || robot_mix != state.target_robot ||
        tone_mode != state.target_tone || echo_mix != state.target_echo ||
        tremolo_mix != state.target_tremolo) {
        state.target_semitones = semitones;
        state.target_robot = robot_mix;
        state.target_tone = tone_mode;
        state.target_echo = echo_mix;
        state.target_tremolo = tremolo_mix;
        state.target_ratio = powf(2.0f, semitones / 12.0f);
        state.target_pitch_wet = semitones == 0.0f ? 0.0f : 1.0f;
        state.ratio_step = (state.target_ratio - state.pitch_ratio) / CONTROL_RAMP;
        state.pitch_wet_step = (state.target_pitch_wet - state.pitch_wet) / CONTROL_RAMP;
        state.robot_wet_step = (state.target_robot - state.robot_wet) / CONTROL_RAMP;
        state.echo_wet_step = (state.target_echo - state.echo_wet) / CONTROL_RAMP;
        state.tremolo_wet_step = (state.target_tremolo - state.tremolo_wet) / CONTROL_RAMP;
        for (unsigned tone = 0; tone < VOICE_TONE_COUNT; ++tone) {
            const float target = tone == (unsigned)tone_mode ? 1.0f : 0.0f;
            state.tone_steps[tone] = (target - state.tone_weights[tone]) / CONTROL_RAMP;
        }
        state.ramp_remaining = CONTROL_RAMP;
    }
    normalize_oscillator(&state.carrier_sin, &state.carrier_cos);
    normalize_oscillator(&state.tremolo_sin, &state.tremolo_cos);

    for (size_t i = 0; i < count; ++i) {
        const int16_t input = samples[i];
        state.history[state.write_pos] = input;
        if (state.ramp_remaining > 0) {
            state.pitch_ratio += state.ratio_step;
            state.pitch_wet += state.pitch_wet_step;
            state.robot_wet += state.robot_wet_step;
            state.echo_wet += state.echo_wet_step;
            state.tremolo_wet += state.tremolo_wet_step;
            for (unsigned tone = 0; tone < VOICE_TONE_COUNT; ++tone) {
                state.tone_weights[tone] += state.tone_steps[tone];
            }
            if (--state.ramp_remaining == 0) {
                state.pitch_ratio = state.target_ratio;
                state.pitch_wet = state.target_pitch_wet;
                state.robot_wet = state.target_robot;
                state.echo_wet = state.target_echo;
                state.tremolo_wet = state.target_tremolo;
                for (unsigned tone = 0; tone < VOICE_TONE_COUNT; ++tone) {
                    state.tone_weights[tone] = tone == (unsigned)state.target_tone ? 1.0f : 0.0f;
                }
            }
        }
        float output = input;
        if (state.pitch_wet > 0.0f) output += (shifted_sample() - output) * state.pitch_wet;
        output = coloured_sample(output);
        output *= 1.0f + state.robot_wet * (state.carrier_sin - 1.0f);
        output *= 1.0f - 0.5f * state.tremolo_wet * (1.0f + state.tremolo_sin);

        const float delayed = state.echo[state.echo_pos];
        /* Normalized feedback and wet/dry mixing keep steady gain at or below unity. */
        state.echo[state.echo_pos] = saturated_pcm(0.75f * output + 0.25f * delayed);
        output += state.echo_wet * (delayed - output);
        if (state.pitch_wet > 0.0f || state.robot_wet > 0.0f || state.echo_wet > 0.0f ||
            state.tremolo_wet > 0.0f || state.tone_weights[VOICE_TONE_NATURAL] != 1.0f) {
            samples[i] = saturated_pcm(output);
        }

        /* Read speed = 1 - delay change, so this signed step produces the ratio. */
        state.pitch_phase += (1.0f - state.pitch_ratio) / DELAY_RANGE;
        if (state.pitch_phase < 0.0f) state.pitch_phase += 1.0f;
        if (state.pitch_phase >= 1.0f) state.pitch_phase -= 1.0f;
        const float next_carrier = state.carrier_sin * 0.999930605147f +
                                   state.carrier_cos * 0.011780699937f;
        state.carrier_cos = state.carrier_cos * 0.999930605147f -
                            state.carrier_sin * 0.011780699937f;
        state.carrier_sin = next_carrier;
        const float next_tremolo = state.tremolo_sin * 0.999999785816f +
                                   state.tremolo_cos * 0.000654498423f;
        state.tremolo_cos = state.tremolo_cos * 0.999999785816f -
                            state.tremolo_sin * 0.000654498423f;
        state.tremolo_sin = next_tremolo;
        state.write_pos = (state.write_pos + 1) & HISTORY_MASK;
        if (++state.echo_pos == ECHO_FRAMES) state.echo_pos = 0;
    }
}

void voice_effect_process_tuned(int16_t *samples, size_t count,
                                float semitones, float robot_mix)
{
    voice_effect_process_full(samples, count, semitones, robot_mix,
                              VOICE_TONE_NATURAL, 0.0f, 0.0f);
}

void voice_effect_process(int16_t *samples, size_t count, voice_mode_t mode)
{
    float semitones = 0.0f;
    if (mode == VOICE_LOW) semitones = -4.0f;
    if (mode == VOICE_HIGH) semitones = 4.0f;
    voice_effect_process_tuned(samples, count, semitones, 0.0f);
}
