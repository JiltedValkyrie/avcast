/*
   dc-videocodec: Audio Lab 3-Mode Spatial Output (Stereo / PLII / Binaural HP)

   dcv_audio.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths, Audio Lab
*/

#include "dcv_audio.h"

#define DCV_AUDIO_DEFAULT_RATE   22050u
#define DCV_AUDIO_INV_I16        (1.0f / 32768.0f)
#define DCV_AUDIO_I16_MAX_F      32767.0f
#define DCV_AUDIO_PL2_FRONT_G    0.70f
#define DCV_AUDIO_PL2_CENTER_G   0.42426407f /* 0.60 * sqrt(0.5) */
#define DCV_AUDIO_PL2_SUR_G      0.35f
#define DCV_AUDIO_XFEED_SCALE    0.45f
#define DCV_AUDIO_SPK_AZ_RAD     (SHZ_F_PI / 6.0f) /* +/- 30 deg virtual studio speakers */

void dcv_audio_init(dcv_audio_dsp_t *dsp, uint32_t sample_rate, al_output_mode_t mode) {
    float scaled_itd;
    float wc;

    KSMA_ZERO_OBJECT(dsp);
    dsp->sample_rate = (sample_rate > 0u) ? sample_rate : DCV_AUDIO_DEFAULT_RATE;
    dsp->mode = mode;

    al_pl2_hilbert_init(&dsp->pl2);
    al_binaural_place(AL_OUTPUT_HEADPHONES_BINAURAL, -DCV_AUDIO_SPK_AZ_RAD, &dsp->cue_left);
    al_binaural_place(AL_OUTPUT_HEADPHONES_BINAURAL, +DCV_AUDIO_SPK_AZ_RAD, &dsp->cue_right);

    /* Scale Woodworth ITD delay from 44.1 kHz to the stream's sample rate. */
    scaled_itd = dsp->cue_left.itd_right_smp * (float)dsp->sample_rate
               * shz_invf_fsrra(AL_BIN_SAMPLE_RATE_HZ);
    scaled_itd = shz_clampf(scaled_itd + 0.5f, 1.0f, (float)DCV_AUDIO_RING_MASK);
    dsp->itd_delay_smp = (uint32_t)scaled_itd;

    dsp->xfeed_gain = dsp->cue_left.gain_right * DCV_AUDIO_XFEED_SCALE;
    dsp->norm_gain  = shz_invf_fsrra(1.0f + dsp->xfeed_gain);

    wc = SHZ_F_TAU * dsp->cue_left.lpf_hz_right * shz_invf_fsrra((float)dsp->sample_rate);
    dsp->lpf_alpha = shz_clampf(wc * shz_invf_fsrra(1.0f + wc), 0.05f, 0.95f);
}

void dcv_audio_reset(dcv_audio_dsp_t *dsp) {
    al_pl2_hilbert_init(&dsp->pl2);
    ksma_zero_bytes(dsp->ring_l, sizeof(dsp->ring_l));
    ksma_zero_bytes(dsp->ring_r, sizeof(dsp->ring_r));
    dsp->ring_pos = 0u;
    dsp->lpf_l = 0.0f;
    dsp->lpf_r = 0.0f;
}

void dcv_audio_set_mode(dcv_audio_dsp_t *dsp, al_output_mode_t mode) {
    if (dsp->mode != mode) {
        dsp->mode = mode;
        dcv_audio_reset(dsp);
    }
}

al_output_mode_t dcv_audio_next_mode(al_output_mode_t mode) {
    if (mode == AL_OUTPUT_STEREO) {
        return AL_OUTPUT_PLII_RECEIVER;
    }
    if (mode == AL_OUTPUT_PLII_RECEIVER) {
        return AL_OUTPUT_HEADPHONES_BINAURAL;
    }
    return AL_OUTPUT_STEREO;
}

const char *dcv_audio_mode_name(al_output_mode_t mode) {
    switch (mode) {
    case AL_OUTPUT_PLII_RECEIVER:       return "PRO LOGIC II";
    case AL_OUTPUT_HEADPHONES_BINAURAL: return "BINAURAL HP";
    default:                            return "STEREO";
    }
}

static inline int16_t dcv_audio_f32_to_i16_(float x) {
    const float c = shz_clampf(x, -1.0f, 1.0f);
    return (int16_t)(c * DCV_AUDIO_I16_MAX_F);
}

void dcv_audio_process_i16(dcv_audio_dsp_t *dsp, int16_t *interleaved_lr, size_t stereo_frames) {
    size_t i;

    if (!dsp || !interleaved_lr || stereo_frames == 0u || dsp->mode == AL_OUTPUT_STEREO) {
        return;
    }

    if (dsp->mode == AL_OUTPUT_PLII_RECEIVER) {
        for (i = 0u; i < stereo_frames; i++) {
            const float l = (float)interleaved_lr[i * 2u] * DCV_AUDIO_INV_I16;
            const float r = (float)interleaved_lr[i * 2u + 1u] * DCV_AUDIO_INV_I16;
            const float mid  = 0.5f * (l + r);
            const float side = 0.5f * (l - r);
            al_pl2_frame_t frame;
            float lt, rt;

            frame.fl = DCV_AUDIO_PL2_FRONT_G * l;
            frame.fr = DCV_AUDIO_PL2_FRONT_G * r;
            frame.c  = DCV_AUDIO_PL2_CENTER_G * mid;
            frame.sl = DCV_AUDIO_PL2_SUR_G * side;
            frame.sr = -DCV_AUDIO_PL2_SUR_G * side;
            al_pl2_encode_sample(&dsp->pl2, &frame, &lt, &rt);

            interleaved_lr[i * 2u]      = dcv_audio_f32_to_i16_(lt);
            interleaved_lr[i * 2u + 1u] = dcv_audio_f32_to_i16_(rt);
        }
        return;
    }

    /* AL_OUTPUT_HEADPHONES_BINAURAL: virtual +/-30 deg studio speaker crossfeed */
    {
        const uint32_t delay = dsp->itd_delay_smp;
        const float alpha = dsp->lpf_alpha;
        const float xfeed = dsp->xfeed_gain;
        const float norm  = dsp->norm_gain;
        uint32_t pos = dsp->ring_pos;
        float lpf_l = dsp->lpf_l;
        float lpf_r = dsp->lpf_r;

        for (i = 0u; i < stereo_frames; i++) {
            const float l = (float)interleaved_lr[i * 2u] * DCV_AUDIO_INV_I16;
            const float r = (float)interleaved_lr[i * 2u + 1u] * DCV_AUDIO_INV_I16;
            const uint32_t del_idx = (pos - delay) & DCV_AUDIO_RING_MASK;
            const float del_l = dsp->ring_l[del_idx];
            const float del_r = dsp->ring_r[del_idx];

            dsp->ring_l[pos] = l;
            dsp->ring_r[pos] = r;

            lpf_l += alpha * (del_r - lpf_l);
            lpf_r += alpha * (del_l - lpf_r);

            interleaved_lr[i * 2u]      = dcv_audio_f32_to_i16_((l + xfeed * lpf_l) * norm);
            interleaved_lr[i * 2u + 1u] = dcv_audio_f32_to_i16_((r + xfeed * lpf_r) * norm);
            pos = (pos + 1u) & DCV_AUDIO_RING_MASK;
        }
        dsp->ring_pos = pos;
        dsp->lpf_l = lpf_l;
        dsp->lpf_r = lpf_r;
    }
}
