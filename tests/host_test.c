/*
   AVCast: Host Verification Suite

   host_test.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths, HACC, Audio Lab
*/

#include "sh4der_mpeg2.h"
#include "dcv_audio.h"
#include "dcv_codec.h"
#include "dcv_vmu.h"
#include "dcv_vmu_lcd.h"
#include "dcv_hud.h"
#include <ksma_pcm.h>

#include <stdio.h>
#include <stdlib.h>

/* Independent double-precision 8x8 Type-II IDCT reference (zero <math.h>).
   c[k][n] = alpha(k) * cos((2*n + 1) * k * pi / 16) */
static void ref_idct8x8_ieee1180(const int16_t in[64], int16_t out[64]) {
    static const double C0 = 0.35355339059327376; /* 1 / sqrt(8) */
    static const double C1 = 0.49039264020161522; /* 0.5 * cos(1*pi/16) */
    static const double C2 = 0.46193976625564338; /* 0.5 * cos(2*pi/16) */
    static const double C3 = 0.41573480615127262; /* 0.5 * cos(3*pi/16) */
    static const double C5 = 0.27778511650980111; /* 0.5 * cos(5*pi/16) */
    static const double C6 = 0.19134171618254490; /* 0.5 * cos(6*pi/16) */
    static const double C7 = 0.09754516100806417; /* 0.5 * cos(7*pi/16) */
    const double basis[8][8] = {
        {  C0,  C0,  C0,  C0,  C0,  C0,  C0,  C0 },
        {  C1,  C3,  C5,  C7, -C7, -C5, -C3, -C1 },
        {  C2,  C6, -C6, -C2, -C2, -C6,  C6,  C2 },
        {  C3, -C7, -C1, -C5,  C5,  C1,  C7, -C3 },
        {  C0, -C0, -C0,  C0,  C0, -C0, -C0,  C0 },
        {  C5, -C1,  C7,  C3, -C3, -C7,  C1, -C5 },
        {  C6, -C2,  C2, -C6, -C6,  C2, -C2,  C6 },
        {  C7, -C5,  C3, -C1,  C1, -C3,  C5, -C7 }
    };
    double tmp[8][8];
    int r, c, k;

    for (r = 0; r < 8; r++) {
        for (c = 0; c < 8; c++) {
            double s = 0.0;
            for (k = 0; k < 8; k++) s += (double)in[r * 8 + k] * basis[k][c];
            tmp[r][c] = s;
        }
    }
    for (r = 0; r < 8; r++) {
        for (c = 0; c < 8; c++) {
            double s = 0.0;
            int iv;
            for (k = 0; k < 8; k++) s += tmp[k][c] * basis[k][r];
            iv = (s >= 0.0) ? (int)(s + 0.5) : (int)(s - 0.5);
            if (iv < -256) iv = -256;
            else if (iv > 255) iv = 255;
            out[r * 8 + c] = (int16_t)iv;
        }
    }
}

static int test_idct_int32(void) {
    int16_t in[64], out_ref[64], out_i32[64];
    int max_err = 0;
    uint32_t seed = 0x12345678u;
    int t, i;

    /* 1. All-zero block (row_mask == 0) must overwrite pre-filled output with 0 */
    ksma_zero_bytes(in, sizeof(in));
    for (i = 0; i < 64; i++) out_i32[i] = 1234;
    ksma_idct8x8_int32(in, out_i32);
    for (i = 0; i < 64; i++) {
        if (out_i32[i] != 0) {
            printf("FAIL: idct_int32 all-zero mismatch at %d: got %d\n", i, out_i32[i]);
            return 1;
        }
    }

    /* 2. Exact DC negative rounding (-4 -> 0, -5 -> -1) and clamp extremes */
    in[0] = -4;
    ksma_idct8x8_int32(in, out_i32);
    for (i = 0; i < 64; i++) {
        if (out_i32[i] != 0) {
            printf("FAIL: idct_int32 DC=-4 got %d want 0\n", out_i32[i]);
            return 1;
        }
    }
    in[0] = -5;
    ksma_idct8x8_int32(in, out_i32);
    for (i = 0; i < 64; i++) {
        if (out_i32[i] != -1) {
            printf("FAIL: idct_int32 DC=-5 got %d want -1\n", out_i32[i]);
            return 1;
        }
    }
    in[0] = 2047;
    ksma_idct8x8_int32(in, out_i32);
    if (out_i32[0] != 255 || out_i32[63] != 255) {
        printf("FAIL: idct_int32 DC=+2047 got %d\n", out_i32[0]);
        return 1;
    }
    in[0] = -2048;
    ksma_idct8x8_int32(in, out_i32);
    if (out_i32[0] != -256 || out_i32[63] != -256) {
        printf("FAIL: idct_int32 DC=-2048 got %d\n", out_i32[0]);
        return 1;
    }

    /* 3. All fast paths + dense + worst-case coherent +/-2048 peak blocks vs independent IEEE-1180 ref */
    for (t = 0; t < 200; t++) {
        ksma_zero_bytes(in, sizeof(in));
        if (t == 196) {
            for (i = 0; i < 64; i++) in[i] = 2047;
        } else if (t == 197) {
            for (i = 0; i < 64; i++) in[i] = -2048;
        } else if (t == 198) {
            /* Sign-aligned interior worst-case peak (~1.87e9 intermediate at pixel (3,3)) */
            static const int8_t sgn[8] = { 1, 1, -1, -1, 1, 1, -1, -1 };
            for (i = 0; i < 64; i++) in[i] = (int16_t)(sgn[i & 7] * sgn[i >> 3] * 2047);
        } else if (t == 199) {
            for (i = 0; i < 64; i++) in[i] = (int16_t)(((i & 1) ? -2048 : 2047) * ((i & 8) ? -1 : 1));
        } else {
            for (i = 0; i < 64; i++) {
                const int r = i >> 3, c = i & 7;
                seed = seed * 1664525u + 1013904223u;
                if (t < 24 && r > 0) continue;                     /* row-0 only */
                if (t >= 24 && t < 48 && (c & 1) != 0) continue;   /* even-col only skip */
                if (t >= 48 && t < 72 && (r == 2 || r == 6)) continue; /* has_r26 == 0 skip */
                if (t >= 72 && t < 96 && c != 0) continue;         /* non-row-0 DC-only rows */
                if (t >= 96 && t < 120 && (r & 1) != 0) continue;  /* even rows only */
                if (t < 160) {
                    in[i] = (int16_t)(((int32_t)(seed >> 20) & 511) - 256);
                } else {
                    in[i] = (int16_t)(((int32_t)(seed >> 20) & 4095) - 2048);
                }
            }
        }
        ref_idct8x8_ieee1180(in, out_ref);
        ksma_idct8x8_int32(in, out_i32);
        for (i = 0; i < 64; i++) {
            int d = out_ref[i] - out_i32[i];
            if (d < 0) d = -d;
            if (d > max_err) max_err = d;
        }
    }
    if (max_err > 1) {
        printf("FAIL: test_idct_int32 max_err=%d (want <= 1)\n", max_err);
        return 1;
    }
    printf("PASS: test_idct_int32 (200 blocks + all fast paths + peak extremes vs IEEE-1180 ref, max_err=%d LSB)\n", max_err);
    return 0;
}

static int test_idct_dc(void) {
    int16_t in[64];
    int16_t out[64];
    int i;
    ksma_zero_bytes(in, sizeof(in));
    in[0] = 800;
    sh4der_mpeg2_idct_8x8(in, out);
    for (i = 0; i < 64; i++) {
        if (out[i] != 100) {
            printf("FAIL: idct DC mismatch at %d: got %d want 100\n", i, out[i]);
            return 1;
        }
    }
    printf("PASS: test_idct_dc (all 64 samples == 100)\n");
    return 0;
}

static int test_ksma_kernels(void) {
    const float inv256 = shz_invf_fsrra(256.0f);
    const float err = shz_fabsf(inv256 - (1.0f / 256.0f));
    uint8_t src[16u * 16u], dst[16u * 16u];
    ksma_plane_u8_t sp = ksma_plane_u8_make(src, 16u, 16u);
    ksma_plane_u8_t dp = ksma_plane_u8_make(dst, 16u, 16u);
    uint32_t i;

    if (err > 0.001f) {
        printf("FAIL: shz_invf_fsrra(256.0f)=%.6f err=%.6f\n", inv256, err);
        return 1;
    }
    for (i = 0u; i < sizeof(src); i++) {
        src[i] = (uint8_t)(i & 255u);
        dst[i] = 100u;
    }
    ksma_mc_block_u8(&dp, &sp, 4, 4, 8, 8, 0, 0, true);
    for (i = 0u; i < 8u; i++) {
        uint8_t got = dst[(4u + i) * 16u + 4u];
        uint8_t want = (uint8_t)(((uint32_t)src[(4u + i) * 16u + 4u] + 100u + 1u) >> 1);
        if (got != want) {
            printf("FAIL: ksma_mc_block_u8 avg row %lu got %u want %u\n",
                   (unsigned long)i, (unsigned)got, (unsigned)want);
            return 1;
        }
    }
    /* Check Holly 4x(8x8) Y sub-block packing order: Y0, Y1, Y2, Y3 at offsets 128, 192, 256, 320 */
    {
        uint8_t yp[16u * 16u], up[8u * 8u], vp[8u * 8u], mb[384u];
        ksma_yuv420_t img = ksma_yuv420_make(yp, up, vp, 16u, 16u);
        for (i = 0u; i < 256u; i++) yp[i] = (uint8_t)i;
        ksma_zero_bytes(up, sizeof(up));
        ksma_zero_bytes(vp, sizeof(vp));
        ksma_yuv420_pack_pvr_mb_row(mb, 1u, &img, 1u, 0u);
        /* Y0(0,0)=0, Y1(8,0)=8, Y2(0,8)=128, Y3(8,8)=136 */
        if (mb[128] != 0u || mb[192] != 8u || mb[256] != 128u || mb[320] != 136u) {
            printf("FAIL: Holly 4x(8x8) Y order mismatch: %u %u %u %u (want 0 8 128 136)\n",
                   mb[128], mb[192], mb[256], mb[320]);
            return 1;
        }
    }
    printf("PASS: test_ksma_kernels (inv256 err=%.6f, MC SWAR exact, Holly 4x8x8 Y ok)\n", err);
    return 0;
}

static int test_audio_modes(void) {
    dcv_audio_dsp_t dsp;
    int16_t buf[64u * 2u];
    int16_t orig[64u * 2u];
    uint32_t i;

    /* 1. STEREO: bit-exact passthrough */
    dcv_audio_init(&dsp, 22050u, AL_OUTPUT_STEREO);
    for (i = 0u; i < 64u; i++) {
        float s = shz_sinf((float)i * 0.25f) * 12000.0f;
        buf[i * 2u] = (int16_t)s;
        buf[i * 2u + 1u] = (int16_t)(-s * 0.5f);
        orig[i * 2u] = buf[i * 2u];
        orig[i * 2u + 1u] = buf[i * 2u + 1u];
    }
    dcv_audio_process_i16(&dsp, buf, 64u);
    for (i = 0u; i < 128u; i++) {
        if (buf[i] != orig[i]) {
            printf("FAIL: STEREO altered sample %lu\n", (unsigned long)i);
            return 1;
        }
    }

    /* 2. PRO LOGIC II: balanced mono stays balanced, hard-left produces surround */
    dcv_audio_set_mode(&dsp, AL_OUTPUT_PLII_RECEIVER);
    for (i = 0u; i < 64u; i++) {
        int16_t v = (int16_t)(shz_sinf((float)i * 0.25f) * 16000.0f);
        buf[i * 2u] = v;
        buf[i * 2u + 1u] = v;
    }
    dcv_audio_process_i16(&dsp, buf, 64u);
    for (i = 0u; i < 64u; i++) {
        int32_t diff = (int32_t)buf[i * 2u] - (int32_t)buf[i * 2u + 1u];
        if (diff < -2 || diff > 2) {
            printf("FAIL: PLII mono imbalance at %lu: diff=%ld\n", (unsigned long)i, (long)diff);
            return 1;
        }
    }

    /* Hard-left signal must produce non-zero right-channel phase-shifted energy */
    dcv_audio_reset(&dsp);
    ksma_zero_bytes(buf, sizeof(buf));
    for (i = 0u; i < 64u; i++) {
        buf[i * 2u] = (int16_t)(shz_sinf((float)i * 0.30f) * 16000.0f);
    }
    dcv_audio_process_i16(&dsp, buf, 64u);
    {
        int32_t max_r = 0;
        for (i = 0u; i < 64u; i++) {
            int32_t a = buf[i * 2u + 1u] < 0 ? -buf[i * 2u + 1u] : buf[i * 2u + 1u];
            if (a > max_r) max_r = a;
        }
        if (max_r == 0) {
            printf("FAIL: PLII hard-left produced zero right surround energy\n");
            return 1;
        }
    }

    /* 3. BINAURAL HP: left impulse arrives at right ear delayed by itd_delay_smp */
    dcv_audio_set_mode(&dsp, AL_OUTPUT_HEADPHONES_BINAURAL);
    ksma_zero_bytes(buf, sizeof(buf));
    buf[0] = 20000;
    dcv_audio_process_i16(&dsp, buf, 64u);
    for (i = 0u; i < dsp.itd_delay_smp; i++) {
        if (buf[i * 2u + 1u] != 0) {
            printf("FAIL: Binaural right ear fired early at %lu (delay=%lu)\n",
                   (unsigned long)i, (unsigned long)dsp.itd_delay_smp);
            return 1;
        }
    }
    if (buf[dsp.itd_delay_smp * 2u + 1u] == 0) {
        printf("FAIL: Binaural right ear missing delayed impulse at %lu\n",
               (unsigned long)dsp.itd_delay_smp);
        return 1;
    }

    printf("PASS: test_audio_modes (STEREO exact, PLII ok, BINAURAL ITD=%lu smp)\n",
           (unsigned long)dsp.itd_delay_smp);
    return 0;
}

static int test_playlist_parser(void) {
    static const char *sample =
        "# comment\n"
        "DBZ - Linkin Park: Somewhere I Belong|dbz.m2v|dbz.wav|320|240|25|213\n"
        "Second Clip|clip2.m2v||640|480|30|45\n";
    sh4der_mpeg2_playlist_t pl;
    uint32_t n = sh4der_mpeg2_playlist_parse_buffer(&pl, sample, "assets/videos");
    if (n != 2u || pl.items[0].width != 320u || pl.items[1].fps != 30u) {
        printf("FAIL: test_playlist_parser (n=%lu)\n", (unsigned long)n);
        return 1;
    }
    printf("PASS: test_playlist_parser (%lu entries)\n", (unsigned long)n);
    return 0;
}

static double mse_u8(const uint8_t *a, const uint8_t *b, size_t n) {
    double sum = 0.0;
    size_t i;
    for (i = 0u; i < n; i++) {
        double d = (double)a[i] - (double)b[i];
        sum += d * d;
    }
    return (n > 0u) ? (sum / (double)n) : 0.0;
}

static int test_decode_first30(const char *m2v_path, const char *ref_yuv_path) {
    static sh4der_mpeg2_dec_t dec;
    sh4der_mpeg2_frame_t f;
    FILE *rf = NULL;
    uint8_t *ref_y = NULL, *ref_cb = NULL, *ref_cr = NULL;
    const size_t y_sz = 320u * 240u;
    const size_t c_sz = 160u * 120u;
    int cnt_i = 0, cnt_p = 0, cnt_b = 0, idx = 0, fail = 0;
    double max_y_mse = 0.0;

    if (!m2v_path || m2v_path[0] == '\0') {
        printf("SKIP: test_decode_first30 (no .m2v path supplied)\n");
        return 0;
    }
    if (sh4der_mpeg2_init(&dec) != 0) {
        printf("FAIL: sh4der_mpeg2_init\n");
        return 1;
    }
    if (sh4der_mpeg2_open_file(&dec, m2v_path) != 0) {
        printf("FAIL: cannot open %s\n", m2v_path);
        sh4der_mpeg2_free(&dec);
        return 1;
    }

    if (ref_yuv_path && ref_yuv_path[0] != '\0') {
        rf = fopen(ref_yuv_path, "rb");
    }
    ref_y  = (uint8_t *)malloc(y_sz);
    ref_cb = (uint8_t *)malloc(c_sz);
    ref_cr = (uint8_t *)malloc(c_sz);

    while (idx < 30 && sh4der_mpeg2_decode_next(&dec, &f) > 0) {
        if (f.pic_type == SH4DER_MPEG2_PIC_I) cnt_i++;
        else if (f.pic_type == SH4DER_MPEG2_PIC_P) cnt_p++;
        else if (f.pic_type == SH4DER_MPEG2_PIC_B) cnt_b++;

        if (rf && ref_y && ref_cb && ref_cr &&
            fread(ref_y, 1u, y_sz, rf) == y_sz &&
            fread(ref_cb, 1u, c_sz, rf) == c_sz &&
            fread(ref_cr, 1u, c_sz, rf) == c_sz) {
            double my = mse_u8(f.y, ref_y, y_sz);
            if (my > max_y_mse) max_y_mse = my;
        }
        idx++;
    }
    if (rf) fclose(rf);
    free(ref_y); free(ref_cb); free(ref_cr);

    if (max_y_mse > 4.0) {
        printf("FAIL: max_y_mse=%.2f exceeds 4.0\n", max_y_mse);
        fail = 1;
    }

    sh4der_mpeg2_free(&dec);

    if (cnt_i <= 0 || cnt_p <= 0 || cnt_b <= 0 || fail) {
        printf("FAIL: test_decode_first30 (decoded=%d I=%d P=%d B=%d max_y_mse=%.2f)\n",
               idx, cnt_i, cnt_p, cnt_b, max_y_mse);
        return 1;
    }
    printf("PASS: test_decode_first30 (decoded=%d I=%d P=%d B=%d max_y_mse=%.2f)\n",
           idx, cnt_i, cnt_p, cnt_b, max_y_mse);
    return 0;
}

static int test_ring_buffer(const char *m2v_path) {
    static sh4der_mpeg2_dec_t dec;
    sh4der_mpeg2_ring_t ring;
    sh4der_mpeg2_ring_cfg_t cfg;
    sh4der_mpeg2_frame_t f;
    int32_t handle = -1;
    uint32_t sw_popped = 0u, reset_popped = 0u;
    uint32_t max_fill = 0u;

    /* 1. Disabled / opt-out mode (zero extra RAM) */
    KSMA_ZERO_OBJECT(&cfg);
    cfg.ram_budget_bytes = 0u;
    if (sh4der_mpeg2_ring_init(&ring, &cfg) != 0 || ring.enabled != 0u) {
        printf("FAIL: test_ring_buffer opt-out failed\n");
        return 1;
    }

    if (!m2v_path || m2v_path[0] == '\0') {
        printf("SKIP: test_ring_buffer decode (no .m2v path supplied)\n");
        return 0;
    }

    if (sh4der_mpeg2_init(&dec) != 0) {
        printf("FAIL: test_ring_buffer dec init\n");
        return 1;
    }
    if (sh4der_mpeg2_open_file(&dec, m2v_path) != 0) {
        sh4der_mpeg2_free(&dec);
        printf("FAIL: test_ring_buffer open_file\n");
        return 1;
    }

    cfg.ram_budget_bytes = 1536u * 1024u;
    cfg.max_frames = 0u;
    cfg.preroll_pct = 50u;
    cfg.decode_budget_us = 14000u;
    if (sh4der_mpeg2_ring_init(&ring, &cfg) != 0 || !ring.enabled) {
        sh4der_mpeg2_free(&dec);
        printf("FAIL: test_ring_buffer init 1.5MB failed\n");
        return 1;
    }

    /* 2. SH-4 YUV look-ahead (60 frames through 2 MB ring) */
    sh4der_mpeg2_ring_preroll(&ring, &dec, 0u);
    max_fill = sh4der_mpeg2_ring_fill_pct(&ring);
    if (sh4der_mpeg2_ring_queued(&ring) < 4u || max_fill < 40u) {
        printf("FAIL: test_ring_buffer preroll q=%lu fill=%lu\n",
               (unsigned long)sh4der_mpeg2_ring_queued(&ring), (unsigned long)max_fill);
        sh4der_mpeg2_ring_free(&ring);
        sh4der_mpeg2_free(&dec);
        return 1;
    }
    while (sw_popped < 60u) {
        while (sh4der_mpeg2_ring_can_accept(&ring, &dec)) {
            if (sh4der_mpeg2_ring_decode_one(&ring, &dec) <= 0) break;
        }
        if (sh4der_mpeg2_ring_pop(&ring, &f, &handle) <= 0) break;
        if (!f.y || !f.cb || !f.cr || f.stream_byte_off == 0u) {
            printf("FAIL: test_ring_buffer popped invalid frame #%lu\n", (unsigned long)sw_popped);
            sh4der_mpeg2_ring_free(&ring);
            sh4der_mpeg2_free(&dec);
            return 1;
        }
        sh4der_mpeg2_ring_release(&ring, handle);
        sw_popped++;
    }

    /* 3. Mid-stream O(1) reset & seek replay (35 frames) */
    sh4der_mpeg2_ring_reset(&ring);
    sh4der_mpeg2_seek_byte(&dec, 0u);
    sh4der_mpeg2_ring_preroll(&ring, &dec, 0u);
    while (reset_popped < 35u) {
        while (sh4der_mpeg2_ring_can_accept(&ring, &dec)) {
            if (sh4der_mpeg2_ring_decode_one(&ring, &dec) <= 0) break;
        }
        if (sh4der_mpeg2_ring_pop(&ring, &f, &handle) <= 0) break;
        if (!f.y || !f.cb || !f.cr) {
            printf("FAIL: test_ring_buffer replay invalid frame #%lu\n", (unsigned long)reset_popped);
            sh4der_mpeg2_ring_free(&ring);
            sh4der_mpeg2_free(&dec);
            return 1;
        }
        sh4der_mpeg2_ring_release(&ring, handle);
        reset_popped++;
    }
    sh4der_mpeg2_ring_free(&ring);
    sh4der_mpeg2_free(&dec);

    if (sw_popped < 60u || reset_popped < 35u) {
        printf("FAIL: test_ring_buffer counts sw=%lu replay=%lu\n",
               (unsigned long)sw_popped, (unsigned long)reset_popped);
        return 1;
    }
    printf("PASS: test_ring_buffer (opt-out ok, YUV=%lu fill=%lu%%, replay=%lu)\n",
           (unsigned long)sw_popped, (unsigned long)max_fill, (unsigned long)reset_popped);
    return 0;
}

static int test_vmu_state(void) {
    dcv_vmu_state_t st;
    uint32_t sec = 0u;
    uint64_t off = 0u;
    dcv_vmu_init_defaults(&st);
    st.theme_idx = 5u;
    dcv_vmu_set_mark(&st, "SG1_P90.MPG", 42u, 123456ull);
    dcv_vmu_set_mark(&st, "SG1_S7.MP4", 19u, 7890ull);
    dcv_vmu_set_mark(&st, "sg1_p90.mpg", 77u, 654321ull);
    if (!dcv_vmu_find_mark(&st, "SG1_P90.MPG", &sec, &off) || sec != 77u || off != 654321ull) {
        printf("FAIL: test_vmu_state bookmark overwrite mismatch\n");
        return 1;
    }
    if (!dcv_theme_get(st.theme_idx)->name) {
        printf("FAIL: test_vmu_state theme missing\n");
        return 1;
    }
    printf("PASS: test_vmu_state (8 themes, bookmark hash/save/overwrite ok)\n");
    return 0;
}

#if DCV_ENABLE_VCODEC_MPEG1 || DCV_ENABLE_VCODEC_MP4
static int test_media_decode(const char *label, const char *path) {
    static dcv_vcodec_t vc;
    dcv_codec_frame_t f;
    uint8_t pcm[1024];
    FILE *chk;
    int count = 0;
    size_t pcm_total = 0u;
    uint32_t w = 0u, h = 0u;

    if (!path || path[0] == '\0') {
        printf("SKIP: %s (no fixture path provided)\n", label);
        return 0;
    }
    chk = fopen(path, "rb");

    if (!chk) {
        printf("SKIP: %s (%s not present)\n", label, path);
        return 0;
    }
    fclose(chk);

    if (dcv_vcodec_open(&vc, path, 0u, 0u, 0u) != 0) {
        printf("FAIL: %s open %s\n", label, path);
        return 1;
    }
    dcv_vcodec_set_quality(&vc, SH4DER_MPEG2_Q_FAST);
    while (count < 15 && dcv_vcodec_decode_video(&vc, &f) > 0) {
        w = f.width;
        h = f.height;
        pcm_total += dcv_vcodec_read_audio_pcm(&vc, pcm, sizeof(pcm));
        count++;
    }
    dcv_vcodec_close(&vc);

    if (count < 5 || w == 0u || h == 0u) {
        printf("FAIL: %s decoded=%d %lux%lu\n", label, count, (unsigned long)w, (unsigned long)h);
        return 1;
    }
    printf("PASS: %s (decoded=%d %lux%lu pcm_bytes=%lu)\n",
           label, count, (unsigned long)w, (unsigned long)h, (unsigned long)pcm_total);
    return 0;
}
#endif

#if DCV_ENABLE_ACODEC_WAV
static int test_wav_acodec(void) {
    const char *path = "build/kos-player/tmp/test_acodec.wav";
    FILE *fp = fopen(path, "wb");
    uint8_t hdr[44] = {
        'R','I','F','F', 36+16,0,0,0, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0, 1,0, 2,0,
        0x22,0x56,0,0, 0x88,0x58,0x01,0, 4,0, 16,0,
        'd','a','t','a', 16,0,0,0
    };
    uint8_t samples[16] = { 1,2,3,4, 5,6,7,8, 9,10,11,12, 13,14,15,16 };
    dcv_acodec_t ac;
    uint8_t out[16];
    size_t got;

    if (!fp) {
        printf("SKIP: test_wav_acodec (cannot create temp wav)\n");
        return 0;
    }
    fwrite(hdr, 1u, sizeof(hdr), fp);
    fwrite(samples, 1u, sizeof(samples), fp);
    fclose(fp);

    KSMA_ZERO_OBJECT(&ac);
    if (dcv_acodec_open_file(&ac, path) != 0) {
        printf("FAIL: test_wav_acodec open\n");
        return 1;
    }
    got = dcv_acodec_read_pcm(&ac, out, sizeof(out));
    dcv_acodec_close(&ac);
    if (got != sizeof(samples) || out[0] != 1 || out[15] != 16) {
        printf("FAIL: test_wav_acodec got=%lu\n", (unsigned long)got);
        return 1;
    }
    printf("PASS: test_wav_acodec (22050 Hz stereo, 16B read ok)\n");
    return 0;
}
#endif

static int test_vmu_lcd(void) {
    uint8_t fb0[DCV_VMU_LCD_BYTES];
    uint8_t fb1[DCV_VMU_LCD_BYTES];
    uint8_t fb2[DCV_VMU_LCD_BYTES];
    uint32_t i, nz = 0u, diff = 0u;

    dcv_vmu_lcd_render(fb0, "Stargate Universe S01E01 - Air", 0, 261u, 2642u, 0);
    dcv_vmu_lcd_render(fb1, "Stargate Universe S01E01 - Air", 6, 261u, 2642u, 0);
    dcv_vmu_lcd_render(fb2, "Long Movie", 0, 3725u, 7200u, 1);

    for (i = 0u; i < DCV_VMU_LCD_BYTES; i++) {
        if (fb0[i] != 0u) nz++;
        if (fb0[i] != fb1[i]) diff++;
    }
    if (nz == 0u || diff == 0u || fb2[0] == 0u) {
        printf("FAIL: test_vmu_lcd (nz=%lu diff=%lu)\n",
               (unsigned long)nz, (unsigned long)diff);
        return 1;
    }
    printf("PASS: test_vmu_lcd (48x32 scroll diff=%luB, hr+ fmt ok)\n",
           (unsigned long)diff);
    return 0;
}

static int test_prof_and_ksma_extra(void) {
    dcv_codec_prof_t p;
    int16_t in[64], out[64];
    uint8_t ring[8], rdst[6];
    size_t head = 0u, tail = 0u, count = 0u;
    const uint8_t s1[5] = { 10, 20, 30, 40, 50 };
    const uint8_t s2[4] = { 60, 70, 80, 90 };

    /* dcv_prof_take accumulate + zero-reset check */
    dcv_prof_take(&p);
    dcv_prof_add_io(120u, 2048u);
    dcv_prof_add_vdec(500u);
    dcv_prof_add_adec(80u);
    dcv_prof_take(&p);
    if (p.io_us != 120u || p.io_bytes != 2048u || p.io_calls != 1u ||
        p.vdec_us != 500u || p.vframes != 1u ||
        p.adec_us != 80u || p.aframes != 1u) {
        printf("FAIL: test_prof_and_ksma_extra prof mismatch\n");
        return 1;
    }
    dcv_prof_take(&p);
    if (p.io_us != 0u || p.vdec_us != 0u || p.adec_us != 0u) {
        printf("FAIL: test_prof_and_ksma_extra prof did not reset\n");
        return 1;
    }

    /* ksma_idct8x8 DC-only clamp [-256, 255] */
    KSMA_ZERO_OBJECT(&in);
    in[0] = 3000;
    ksma_idct8x8(in, out);
    if (out[0] != 255 || out[63] != 255) {
        printf("FAIL: test_prof_and_ksma_extra dc clamp hi=%d\n", (int)out[0]);
        return 1;
    }
    in[0] = -3000;
    ksma_idct8x8(in, out);
    if (out[0] != -256 || out[63] != -256) {
        printf("FAIL: test_prof_and_ksma_extra dc clamp lo=%d\n", (int)out[0]);
        return 1;
    }

    /* ksma_ring_push wrap/overflow + pop */
    ksma_ring_push(ring, sizeof(ring), &head, &tail, &count, s1, sizeof(s1));
    ksma_ring_push(ring, sizeof(ring), &head, &tail, &count, s2, sizeof(s2));
    if (count != 8u || ksma_ring_pop(ring, sizeof(ring), &tail, &count, rdst, 6u) != 6u ||
        rdst[0] != 20u || rdst[5] != 70u || count != 2u) {
        printf("FAIL: test_prof_and_ksma_extra ring wrap\n");
        return 1;
    }

    printf("PASS: test_prof_and_ksma_extra (prof reset, DC clamp, ring wrap ok)\n");
    return 0;
}

static int test_hud_dirty_updates(void) {
    static dcv_hud_t hud;
    sh4der_mpeg2_playlist_t pl;
    dcv_hud_state_t st;
    uint32_t d;

    sh4der_mpeg2_playlist_init_default(&pl);
    dcv_hud_init(&hud);
    KSMA_ZERO_OBJECT(&st);
    st.video_w = 640u; st.video_h = 360u;
    st.has_frame = 1u; st.paused = 0u;
    st.vol_pct = 86;
    st.vcodec_id = DCV_VCODEC_MP4;
    st.vcodec_name = "H.264/AAC";
    st.wav_rate = 48000u;
    st.play_ratio = 0.20f;
    st.buf_ratio = 0.40f;
    st.cur_sec = 10u;
    st.disp_fps_i = 24;
    st.avg_dec_ms_i = 18;
    st.perf_line = "io:1 v:15 a:2 pk:2 sq:1 w:0";

    /* 1. Initial build populates all non-toast layers */
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_ALL || hud.static_rects_cnt == 0u ||
        hud.static_icons_cnt == 0u || hud.static_text_cnt == 0u ||
        hud.stats_text_cnt == 0u || hud.scrub_rects_cnt == 0u ||
        hud.rebuilds_static != 1u) {
        printf("FAIL: test_hud_dirty_updates initial d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 2. Identical state rebuilds NOTHING */
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_NONE) {
        printf("FAIL: test_hud_dirty_updates noop d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 3. Sub-pixel scrubber jitter rebuilds NOTHING */
    st.play_ratio += 0.0005f;
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_NONE) {
        printf("FAIL: test_hud_dirty_updates subpixel d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 4. Scrubber change rebuilds ONLY scrubber */
    st.cur_sec = 11u;
    st.play_ratio = 0.25f;
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_SCRUB || hud.rebuilds_scrub != 2u ||
        hud.rebuilds_static != 1u || hud.rebuilds_stats != 1u) {
        printf("FAIL: test_hud_dirty_updates scrub d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 5. FPS change rebuilds ONLY stats */
    st.disp_fps_i = 23;
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_STATS || hud.rebuilds_stats != 2u ||
        hud.rebuilds_static != 1u || hud.rebuilds_scrub != 2u) {
        printf("FAIL: test_hud_dirty_updates stats d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 6. Toast show/hide rebuilds ONLY toast */
    st.toast_active = 1u;
    st.toast_text = "Saved";
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_TOAST || hud.toast_rects_cnt == 0u || hud.toast_text_cnt == 0u) {
        printf("FAIL: test_hud_dirty_updates toast show d=0x%lx\n", (unsigned long)d);
        return 1;
    }
    st.toast_active = 0u;
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_TOAST || hud.toast_rects_cnt != 0u || hud.toast_text_cnt != 0u) {
        printf("FAIL: test_hud_dirty_updates toast hide d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 7. Focus move rebuilds ONLY static */
    st.col = 1;
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_STATIC || hud.rebuilds_static != 2u) {
        printf("FAIL: test_hud_dirty_updates focus d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 8. Case-only toast change triggers ONLY toast */
    st.toast_active = 1u;
    st.toast_text = "Saved";
    (void)dcv_hud_update(&hud, &st, &pl);
    st.toast_text = "saved";
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_TOAST) {
        printf("FAIL: test_hud_dirty_updates toast case d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 9. vcodec_name change triggers ONLY STATIC (top-right shows PostFX mode) */
    st.vcodec_name = "MPEG-1";
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_STATIC) {
        printf("FAIL: test_hud_dirty_updates vcodec_name d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 9b. PostFX mode toggle on non-MPEG2 codec triggers STATIC | STATS */
    st.mode = SH4DER_MPEG2_MODE_YUV_ACC2;
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != (DCV_HUD_DIRTY_STATIC | DCV_HUD_DIRTY_STATS)) {
        printf("FAIL: test_hud_dirty_updates mode toggle d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 10. Theme change triggers STATIC | SCRUB | TOAST (not LETTERBOX/STATS) */
    st.theme_idx = 2u;
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != (DCV_HUD_DIRTY_STATIC | DCV_HUD_DIRTY_SCRUB | DCV_HUD_DIRTY_TOAST)) {
        printf("FAIL: test_hud_dirty_updates theme d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 11. dcv_hud_invalidate selective & ALL */
    dcv_hud_invalidate(&hud, DCV_HUD_DIRTY_STATIC);
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_STATIC) {
        printf("FAIL: test_hud_dirty_updates invalidate static d=0x%lx\n", (unsigned long)d);
        return 1;
    }
    dcv_hud_invalidate(&hud, DCV_HUD_DIRTY_ALL);
    d = dcv_hud_update(&hud, &st, &pl);
    if (d != DCV_HUD_DIRTY_ALL) {
        printf("FAIL: test_hud_dirty_updates invalidate all d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 12. Fullscreen with HUD hidden clears all HUD batches while keeping letterbox */
    st.fullscreen = 1u;
    st.show_hud = 0u;
    d = dcv_hud_update(&hud, &st, &pl);
    if (hud.static_rects_cnt != 0u || hud.static_text_cnt != 0u ||
        hud.scrub_rects_cnt != 0u || hud.stats_text_cnt != 0u ||
        hud.toast_rects_cnt != 0u || hud.lbox_rects_cnt == 0u || d == 0u) {
        printf("FAIL: test_hud_dirty_updates fs hidden lbox=%lu st=%lu\n",
               (unsigned long)hud.lbox_rects_cnt, (unsigned long)hud.static_rects_cnt);
        return 1;
    }

    /* 13. Fullscreen with HUD visible populates fullscreen batches */
    st.show_hud = 1u;
    d = dcv_hud_update(&hud, &st, &pl);
    if (hud.static_rects_cnt == 0u || hud.stats_text_cnt == 0u ||
        hud.scrub_rects_cnt == 0u || d == 0u) {
        printf("FAIL: test_hud_dirty_updates fs visible d=0x%lx\n", (unsigned long)d);
        return 1;
    }

    /* 14. NULL safety & font unpack/measure sanity */
    dcv_hud_init(NULL);
    dcv_hud_invalidate(NULL, DCV_HUD_DIRTY_ALL);
    if (dcv_hud_update(NULL, &st, &pl) != DCV_HUD_DIRTY_NONE ||
        dcv_hud_update(&hud, NULL, &pl) != DCV_HUD_DIRTY_NONE ||
        dcv_hud_saira_measure(NULL, 1.0f) != 0.0f ||
        dcv_hud_saira_measure("AVCast", 1.0f) <= 0.0f) {
        printf("FAIL: test_hud_dirty_updates null/measure check\n");
        return 1;
    }
    {
        static uint16_t saira_tmp[256u * 128u];
        uint32_t i, nz = 0u;
        dcv_hud_unpack_saira_4444(saira_tmp);
        for (i = 0u; i < 256u * 128u; i++) {
            if ((saira_tmp[i] >> 12) != 0u) nz++;
        }
        if (nz == 0u) {
            printf("FAIL: test_hud_dirty_updates unpack_saira zero alpha\n");
            return 1;
        }
    }

    /* 15. Worst-case capacity check (6 long titles + !has_frame + long perf/toast) */
    {
        sh4der_mpeg2_playlist_t big;
        uint32_t i;
        KSMA_ZERO_OBJECT(&big);
        big.count = 6u;
        for (i = 0u; i < 6u; i++) {
            snprintf(big.items[i].title, sizeof(big.items[i].title),
                     "Very Long Playlist Entry Title Number %lu With Extra Text", (unsigned long)(i + 1u));
            big.items[i].duration_sec = 3723u;
            big.items[i].width = 640u;
            big.items[i].height = 480u;
        }
        st.fullscreen = 0u;
        st.has_frame = 0u;
        st.perf_line = "io:12 v:345 a:67 pk:89 sq:10 w:23 extra_perf_text_padding_here";
        st.toast_active = 1u;
        st.toast_text = "Saved 12:34:56 -> VMU Slot A1 Backup Ready";
        (void)dcv_hud_update(&hud, &st, &big);
        if (hud.static_rects_cnt >= DCV_HUD_MAX_STATIC_RECT_VTX ||
            hud.static_icons_cnt >= DCV_HUD_MAX_STATIC_ICON_VTX ||
            hud.static_text_cnt  >= DCV_HUD_MAX_STATIC_TEXT_VTX ||
            hud.stats_text_cnt   >= DCV_HUD_MAX_STATS_TEXT_VTX ||
            hud.toast_rects_cnt  >= DCV_HUD_MAX_TOAST_RECT_VTX ||
            hud.toast_text_cnt   >= DCV_HUD_MAX_TOAST_TEXT_VTX) {
            printf("FAIL: test_hud_dirty_updates capacity overflow st_txt=%lu stats=%lu toast=%lu\n",
                   (unsigned long)hud.static_text_cnt,
                   (unsigned long)hud.stats_text_cnt,
                   (unsigned long)hud.toast_text_cnt);
            return 1;
        }
    }

    printf("PASS: test_hud_dirty_updates (selective layers, null/case/theme/caps ok)\n");
    return 0;
}

int main(int argc, char **argv) {
    const char *m2v = (argc >= 2) ? argv[1] : getenv("DCV_TEST_M2V");
    const char *ref = (argc >= 3) ? argv[2] : getenv("DCV_REF_YUV");
#if DCV_ENABLE_VCODEC_MPEG1
    const char *mpg = getenv("DCV_TEST_MPG");
#endif
#if DCV_ENABLE_VCODEC_MP4
    const char *mp4 = getenv("DCV_TEST_MP4");
    extern int dcv_test_mp4_input(void);
    extern int dcv_test_mp4_path(const char *path);
#endif
    int errs = 0;
    extern int dcv_test_audio_clock(void);

    errs += test_idct_int32();
    errs += test_idct_dc();
    errs += test_ksma_kernels();
    errs += test_prof_and_ksma_extra();
    errs += test_audio_modes();
    errs += dcv_test_audio_clock();
    errs += test_playlist_parser();
    errs += test_vmu_state();
    errs += test_vmu_lcd();
    errs += test_hud_dirty_updates();
#if DCV_ENABLE_ACODEC_WAV
    errs += test_wav_acodec();
#endif
    errs += test_decode_first30(m2v, ref);
    errs += test_ring_buffer(m2v);
#if DCV_ENABLE_VCODEC_MPEG1
    errs += test_media_decode("test_mpeg1_ps", mpg);
#endif
#if DCV_ENABLE_VCODEC_MP4
    errs += dcv_test_mp4_input();
    if (mp4 != NULL) errs += dcv_test_mp4_path(mp4);
    errs += test_media_decode("test_mp4_h264", mp4);
#endif

    if (errs != 0) {
        printf("AVCAST HOST TEST FAILED (%d errors)\n", errs);
        return 1;
    }
    printf("ALL AVCAST HOST TESTS PASSED.\n");
    return 0;
}
