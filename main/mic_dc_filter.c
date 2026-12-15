#include "mic_dc_filter.h"

#include <stdbool.h>

/* exp(-2*pi*30/48000), rounded to IEEE-754 binary32. */
static const float COEFFICIENT = 0.9960807097281633f;

typedef struct {
    bool initialized;
    float first_previous_input;
    float first_previous_output;
    float second_previous_input;
    float second_previous_output;
} dc_filter_state_t;

static dc_filter_state_t state;

void mic_dc_filter_reset(void)
{
    state = (dc_filter_state_t) {0};
}

void mic_dc_filter_run(int16_t *samples, size_t count)
{
    if (samples == NULL || count == 0) {
        return;
    }
    if (!state.initialized) {
        state.first_previous_input = (float)samples[0];
        state.second_previous_input = 0.0f;
        state.initialized = true;
    }
    for (size_t i = 0; i < count; ++i) {
        const float input = (float)samples[i];
        const float first = COEFFICIENT *
            (state.first_previous_output + input - state.first_previous_input);
        const float second = COEFFICIENT *
            (state.second_previous_output + first - state.second_previous_input);
        state.first_previous_input = input;
        state.first_previous_output = first;
        state.second_previous_input = first;
        state.second_previous_output = second;

        float output = second;
        if (output > (float)INT16_MAX) output = (float)INT16_MAX;
        if (output < (float)INT16_MIN) output = (float)INT16_MIN;
        samples[i] = (int16_t)output;
    }
}
