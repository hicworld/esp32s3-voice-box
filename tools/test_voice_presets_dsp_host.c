#include "voice_effect.h"

#define EXPORT __declspec(dllexport)

EXPORT void test_reset(void)
{
    voice_effect_reset();
}

EXPORT void test_full(int16_t *samples, size_t count, float pitch, float robot,
                      int tone, float echo, float tremolo)
{
    voice_effect_process_full(samples, count, pitch, robot, tone, echo, tremolo);
}

EXPORT void test_tuned(int16_t *samples, size_t count, float pitch, float robot)
{
    voice_effect_process_tuned(samples, count, pitch, robot);
}

EXPORT void test_legacy(int16_t *samples, size_t count, int mode)
{
    voice_effect_process(samples, count, mode);
}
