/* Verify encoded-byte units, consumed-frame clocks and PCM WAVE format dispatch. */
#include "dcv_audio_clock.h"
#include "dcv_codec.h"

#include <stdio.h>
#include <string.h>
#include <sh4zam/shz_mem.h>

static int failures;

static void check(int value, const char *label)
{
    if (!value) {
        printf("FAIL: audio clock %s\n", label);
        failures++;
    }
}

static void test_sample_units(void)
{
    uint64_t frames = 99u;

    check(dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_PCM16, 2u, 88200u, &frames)
          && frames == 22050u, "stereo PCM16 frames");
    check(dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_PCM16, 1u, 44100u, &frames)
          && frames == 22050u, "mono PCM16 frames");
    check(dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_PCM8, 2u, 44100u, &frames)
          && frames == 22050u, "stereo PCM8 frames");
    check(dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_AICA_ADPCM, 1u, 11025u, &frames)
          && frames == 22050u, "mono ADPCM frames");
    check(dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_AICA_ADPCM, 2u, 22050u, &frames)
          && frames == 22050u, "stereo ADPCM frames");
    check(dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_PCM16, 2u, 3u, &frames)
          && frames == 0u, "partial PCM frame");
    check(dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_AICA_ADPCM, 3u, 2u, &frames)
          && frames == 1u, "quotient and remainder");
    check(dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_AICA_ADPCM, 2u, UINT64_MAX, &frames)
          && frames == UINT64_MAX, "stereo ADPCM maximum count");
    check(!dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_AICA_ADPCM, 1u, UINT64_MAX, &frames)
          && frames == UINT64_MAX, "mono ADPCM overflow preserves output");
    check(!dcv_audio_bytes_to_frames((dcv_audio_sample_format_t)0, 2u, 8u, &frames),
          "invalid format");
    check(!dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_PCM16, 0u, 8u, &frames), "zero channels");
    check(!dcv_audio_bytes_to_frames(DCV_AUDIO_SAMPLE_PCM16, 2u, 8u, NULL), "null output");
    check(dcv_audio_frames_to_us(22050u, 22050u) == 1000000u, "one second");
    check(dcv_audio_frames_to_us(1u, 3u) == 333333u, "fraction rounds down");
    check(dcv_audio_frames_to_us(22050u, 0u) == 0u, "zero rate");
    check(dcv_audio_frames_to_us(UINT64_MAX, 1u) == UINT64_MAX, "timestamp saturation");
    check(dcv_audio_frames_to_us(UINT64_MAX, UINT32_MAX) == 4294967297000000ull,
          "maximum counter without multiply overflow");
}

static void test_rejected_updates(dcv_audio_clock_t *clock)
{
    dcv_audio_clock_t before;

    shz_memcpy(&before, clock, sizeof(before));
    const uint64_t lower = clock->source_last_frames - 1u;

    check(!dcv_audio_clock_update(clock, lower), "regressed observation rejected");
    check(memcmp(&before, clock, sizeof(before)) == 0, "observation preserves state");
    check(!dcv_audio_clock_pause(clock, lower), "regressed pause rejected");
    check(memcmp(&before, clock, sizeof(before)) == 0, "pause preserves state");
    check(!dcv_audio_clock_resume(clock, lower), "regressed resume rejected");
    check(memcmp(&before, clock, sizeof(before)) == 0, "resume preserves state");
    check(!dcv_audio_clock_init(clock, 0u, 0u, 0u), "invalid rebase rejected");
    check(memcmp(&before, clock, sizeof(before)) == 0, "invalid rebase preserves state");
}

static void test_timeline(void)
{
    dcv_audio_clock_t clock = {0};

    check(!dcv_audio_clock_update(&clock, 0u), "uninitialized clock rejected");
    check(dcv_audio_clock_init(&clock, 22050u, 100u, 500000u), "initialize media origin");
    check(dcv_audio_clock_time_us(&clock) == 500000u, "initial media time");
    check(dcv_audio_clock_update(&clock, 22150u), "observe consumed frames");
    check(dcv_audio_clock_time_us(&clock) == 1500000u, "source origin excluded");
    test_rejected_updates(&clock);
    check(dcv_audio_clock_pause(&clock, 22150u), "pause");
    check(dcv_audio_clock_update(&clock, 23150u), "paused source advance");
    check(dcv_audio_clock_pause(&clock, 23650u), "repeated pause");
    check(dcv_audio_clock_time_us(&clock) == 1500000u, "pause freezes media time");
    test_rejected_updates(&clock);
    check(dcv_audio_clock_resume(&clock, 45700u), "resume excludes source advance");
    check(dcv_audio_clock_time_us(&clock) == 1500000u, "resume preserves frozen time");
    check(dcv_audio_clock_resume(&clock, 45700u), "repeated resume");
    check(dcv_audio_clock_update(&clock, 67750u), "advance after resume");
    check(dcv_audio_clock_time_us(&clock) == 2500000u, "only active frames counted");
    check(dcv_audio_clock_init(&clock, 22050u, 0u, 42u), "rebase after backend reset");
    check(dcv_audio_clock_update(&clock, 22050u)
          && dcv_audio_clock_time_us(&clock) == 1000042u, "rebased media position");
    check(dcv_audio_clock_init(&clock, 1u, 0u, UINT64_MAX - 5u), "maximum media origin");
    check(dcv_audio_clock_update(&clock, 1u)
          && dcv_audio_clock_time_us(&clock) == UINT64_MAX, "media addition saturates");
    check(dcv_audio_clock_pause(&clock, 2u), "pause near maximum origin");
    check(dcv_audio_clock_resume(&clock, UINT64_MAX), "pause excludes large counter advance");
    check(dcv_audio_clock_time_us(&clock) == UINT64_MAX, "maximum timestamp stays monotonic");
    check(!dcv_audio_clock_init(NULL, 1u, 0u, 0u), "null initialization");
    check(!dcv_audio_clock_pause(NULL, 0u) && !dcv_audio_clock_resume(NULL, 0u), "null pause");
    check(dcv_audio_clock_time_us(NULL) == 0u, "null time query");
}

int dcv_test_audio_clock(void)
{
    failures = 0;
    test_sample_units();
    test_timeline();
    if (failures == 0) {
        printf("PASS: audio frame units, saturation, pause, rebase and consumed counters\n");
    }
    return failures;
}

#if DCV_ENABLE_ACODEC_WAV
int dcv_test_wav_input(const char *path, int accept)
{
    FILE *const input = fopen(path, "rb");
    dcv_acodec_t codec = {0};
    uint8_t pcm[16];
    int result = 0;

    if (input == NULL) {
        return 1;
    }
    fclose(input);
    const int status = dcv_acodec_open_file(&codec, path);

    if (accept) {
        result = status != 0 || dcv_acodec_read_pcm(&codec, pcm, sizeof(pcm)) != sizeof(pcm);
    } else {
        result = status == 0 || codec.priv != NULL;
    }
    dcv_acodec_close(&codec);
    if (result != 0) printf("FAIL: WAVE format dispatch %s\n", path);
    return result;
}
#endif

#ifdef DCV_AUDIO_CLOCK_TEST_MAIN
int main(int argc, char **argv)
{
    int result = dcv_test_audio_clock();

#if DCV_ENABLE_ACODEC_WAV
    for (int i = 1; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--accept") != 0 && strcmp(argv[i], "--reject") != 0) return 1;
        result += dcv_test_wav_input(argv[i + 1], strcmp(argv[i], "--accept") == 0);
    }
    if ((argc & 1) == 0) return 1;
#else
    (void)argv;
    if (argc != 1) return 1;
#endif
    return result == 0 ? 0 : 1;
}
#endif
