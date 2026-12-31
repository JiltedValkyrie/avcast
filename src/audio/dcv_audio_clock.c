/* Count encoded samples and map consumed-frame observations onto a media timeline. */
#include "dcv_audio_clock.h"
#include <stddef.h>

#define AUDIO_US_PER_SECOND 1000000ull

bool dcv_audio_bytes_to_frames(dcv_audio_sample_format_t format, uint32_t channels,
                              uint64_t encoded_bytes, uint64_t *frames)
{
    if (channels == 0u || frames == NULL) {
        return false;
    }
    uint64_t result;

    switch (format) {
        case DCV_AUDIO_SAMPLE_PCM16:
            result = encoded_bytes / ((uint64_t)channels * 2u);
            break;
        case DCV_AUDIO_SAMPLE_PCM8:
            result = encoded_bytes / channels;
            break;
        case DCV_AUDIO_SAMPLE_AICA_ADPCM:
            if (channels == 1u && encoded_bytes > UINT64_MAX / 2u) {
                return false;
            }
            result = (encoded_bytes / channels) * 2u;
            result += ((encoded_bytes % channels) * 2u) / channels;
            break;
        default:
            return false;
    }
    *frames = result;
    return true;
}

uint64_t dcv_audio_frames_to_us(uint64_t frames, uint32_t sample_rate)
{
    if (sample_rate == 0u) {
        return 0u;
    }
    if (frames <= UINT64_MAX / AUDIO_US_PER_SECOND) {
        return (frames * AUDIO_US_PER_SECOND) / sample_rate;
    }
    const uint64_t seconds = frames / sample_rate;
    const uint64_t fraction = ((frames % sample_rate) * AUDIO_US_PER_SECOND) / sample_rate;

    if (seconds > UINT64_MAX / AUDIO_US_PER_SECOND) {
        return UINT64_MAX;
    }
    const uint64_t whole = seconds * AUDIO_US_PER_SECOND;

    if (fraction > UINT64_MAX - whole) {
        return UINT64_MAX;
    }
    return whole + fraction;
}

bool dcv_audio_clock_init(dcv_audio_clock_t *clock, uint32_t sample_rate,
                         uint64_t source_frames, uint64_t media_us)
{
    if (clock == NULL || sample_rate == 0u) {
        return false;
    }
    clock->source_origin_frames = source_frames;
    clock->source_last_frames = source_frames;
    clock->media_origin_us = media_us;
    clock->position_us = media_us;
    clock->sample_rate = sample_rate;
    clock->paused = false;
    return true;
}

bool dcv_audio_clock_update(dcv_audio_clock_t *clock, uint64_t source_frames)
{
    if (clock == NULL || clock->sample_rate == 0u || source_frames < clock->source_last_frames) {
        return false;
    }
    if (clock->paused) {
        clock->source_origin_frames += source_frames - clock->source_last_frames;
    } else {
        const uint64_t elapsed = source_frames - clock->source_origin_frames;
        const uint64_t duration = dcv_audio_frames_to_us(elapsed, clock->sample_rate);

        if (duration > UINT64_MAX - clock->media_origin_us) {
            clock->position_us = UINT64_MAX;
        } else {
            clock->position_us = clock->media_origin_us + duration;
        }
    }
    clock->source_last_frames = source_frames;
    return true;
}

bool dcv_audio_clock_pause(dcv_audio_clock_t *clock, uint64_t source_frames)
{
    if (!dcv_audio_clock_update(clock, source_frames)) {
        return false;
    }
    clock->paused = true;
    return true;
}

bool dcv_audio_clock_resume(dcv_audio_clock_t *clock, uint64_t source_frames)
{
    if (!dcv_audio_clock_update(clock, source_frames)) {
        return false;
    }
    clock->paused = false;
    return true;
}

uint64_t dcv_audio_clock_time_us(const dcv_audio_clock_t *clock)
{
    return clock != NULL && clock->sample_rate != 0u ? clock->position_us : 0u;
}
