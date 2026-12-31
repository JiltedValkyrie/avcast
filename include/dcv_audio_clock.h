/* Sample-frame timing shared by native audio backends and video presentation. */
#ifndef DCV_AUDIO_CLOCK_H
#define DCV_AUDIO_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Encoded sample width. A frame contains one sample for every channel. */
typedef enum dcv_audio_sample_format {
    DCV_AUDIO_SAMPLE_AICA_ADPCM = 4,
    DCV_AUDIO_SAMPLE_PCM8 = 8,
    DCV_AUDIO_SAMPLE_PCM16 = 16
} dcv_audio_sample_format_t;

/* Caller-owned timeline. A consumed frame is one simultaneous sample per channel.
   Fields are maintained by this API.
   Serialize updates externally. No allocation, hardware access or wall-clock reads occur. */
typedef struct dcv_audio_clock {
    uint64_t source_origin_frames;
    uint64_t source_last_frames;
    uint64_t media_origin_us;
    uint64_t position_us;
    uint32_t sample_rate;
    bool paused;
} dcv_audio_clock_t;

/* Convert cumulative encoded bytes to complete sample frames. Reject invalid formats,
   zero channels, null output or a result exceeding UINT64_MAX. Failure preserves output. */
bool dcv_audio_bytes_to_frames(dcv_audio_sample_format_t format, uint32_t channels,
                              uint64_t encoded_bytes, uint64_t *frames);

/* Convert frames to microseconds, rounding down and saturating at UINT64_MAX.
   A zero rate returns zero. */
uint64_t dcv_audio_frames_to_us(uint64_t frames, uint32_t sample_rate);

/* Start or rebase a timeline at a known backend cursor and media position. Use this after
   seek or a backend counter reset. Invalid arguments leave an existing clock unchanged. */
bool dcv_audio_clock_init(dcv_audio_clock_t *clock, uint32_t sample_rate,
                         uint64_t source_frames, uint64_t media_us);

/* Observe an unwrapped consumed-frame counter. Regressions fail without changing state.
   While paused, source advance is excluded from media time. */
bool dcv_audio_clock_update(dcv_audio_clock_t *clock, uint64_t source_frames);

/* Capture the cursor when pausing or resuming. Resume excludes any source advance during
   pause. A restarting backend must rebase with init() instead of supplying a lower cursor. */
bool dcv_audio_clock_pause(dcv_audio_clock_t *clock, uint64_t source_frames);
bool dcv_audio_clock_resume(dcv_audio_clock_t *clock, uint64_t source_frames);

/* Return the last observed media time, frozen during pause. Invalid clocks return zero. */
uint64_t dcv_audio_clock_time_us(const dcv_audio_clock_t *clock);

#ifdef __cplusplus
}
#endif
#endif
