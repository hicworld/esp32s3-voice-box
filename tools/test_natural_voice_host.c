#include <time.h>
#include "natural_voice.h"

#define EXPORT __declspec(dllexport)

int64_t esp_timer_get_time(void)
{
    return (int64_t)clock() * 1000000 / CLOCKS_PER_SEC;
}

EXPORT void test_reset(void) { natural_voice_reset(); }
EXPORT void test_process(int16_t *samples, size_t count, float pitch, float formant, int enabled)
{
    natural_voice_process(samples, count, pitch, formant, enabled != 0);
}
EXPORT void test_stats(natural_voice_stats_t *stats) { *stats = natural_voice_get_stats(); }
