/* Demonstrate frame-counter timing and pause exclusion using the public clock API. */
#include "dcv_audio_clock.h"
#include <stdio.h>

int main(void)
{
    dcv_audio_clock_t clock = {0};

    if (!dcv_audio_clock_init(&clock, 22050u, 0u, 0u)
        || !dcv_audio_clock_update(&clock, 22050u)) {
        return 1;
    }
    printf("one second: %llu us\n", (unsigned long long)dcv_audio_clock_time_us(&clock));
    if (!dcv_audio_clock_pause(&clock, 22050u)
        || !dcv_audio_clock_resume(&clock, 44100u)
        || !dcv_audio_clock_update(&clock, 66150u)) {
        return 1;
    }
    printf("two active seconds: %llu us\n",
           (unsigned long long)dcv_audio_clock_time_us(&clock));
    return 0;
}
