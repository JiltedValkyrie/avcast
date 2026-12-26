/*
   AVCast: Audio Lab 3-Mode Spatial Output (Stereo / PLII / Binaural HP)

   dcv_audio.h
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths, Audio Lab
*/

/** \file    dcv_audio.h
    \brief   Real-time stereo PCM16 audio output processor supporting three
             listening modes built directly on Audio Lab's al_binaural.h and
             al_pl2.h:
               - AL_OUTPUT_STEREO:              bit-exact passthrough
               - AL_OUTPUT_PLII_RECEIVER:       Pro Logic II-compatible Lt/Rt
               - AL_OUTPUT_HEADPHONES_BINAURAL: virtual +/-30 deg studio speakers
                                                with Woodworth ITD, ILD crossfeed,
                                                and 1-pole head-shadow LPF

    Zero forbidden calls: no sq_cpy, memcpy, memmove, memset, pvr_prim, or <math.h>.
*/

#ifndef DCV_AUDIO_H
#define DCV_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <sh4zam/shz_sh4zam.h>
#include <ksma_fill.h>

#include "al_binaural.h"
#include "al_pl2.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DCV_AUDIO_RING_SIZE 32u
#define DCV_AUDIO_RING_MASK (DCV_AUDIO_RING_SIZE - 1u)

/** \brief Persistent state for real-time stereo PCM16 spatial processing. */
typedef struct dcv_audio_dsp {
    al_output_mode_t  mode;
    uint32_t          sample_rate;
    al_pl2_hilbert_t  pl2;
    al_binaural_cue_t cue_left;
    al_binaural_cue_t cue_right;
    uint32_t          itd_delay_smp;
    float             xfeed_gain;
    float             norm_gain;
    float             lpf_alpha;
    float             ring_l[DCV_AUDIO_RING_SIZE] SHZ_ALIGNAS(8);
    float             ring_r[DCV_AUDIO_RING_SIZE] SHZ_ALIGNAS(8);
    uint32_t          ring_pos;
    float             lpf_l;
    float             lpf_r;
} dcv_audio_dsp_t;

/** \brief Initialize the Audio Lab DSP for a given PCM sample rate and output mode. */
void dcv_audio_init(dcv_audio_dsp_t *dsp, uint32_t sample_rate, al_output_mode_t mode);

/** \brief Reset filter, Hilbert, and ITD delay state (call on seek or track switch). */
void dcv_audio_reset(dcv_audio_dsp_t *dsp);

/** \brief Switch active output mode live without losing stream position. */
void dcv_audio_set_mode(dcv_audio_dsp_t *dsp, al_output_mode_t mode);

/** \brief Cycle to the next listening mode (Stereo -> PLII -> Binaural HP -> Stereo). */
al_output_mode_t dcv_audio_next_mode(al_output_mode_t mode);

/** \brief Human-readable HUD label for an Audio Lab output mode. */
const char *dcv_audio_mode_name(al_output_mode_t mode);

/** \brief Process interleaved 16-bit signed stereo PCM frames in place. */
void dcv_audio_process_i16(dcv_audio_dsp_t *dsp, int16_t *interleaved_lr, size_t stereo_frames);

#ifdef __cplusplus
}
#endif

#endif /* DCV_AUDIO_H */
