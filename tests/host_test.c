/*
   AVCast: Host Verification Suite

   host_test.c
   Copyright (c) 2026 Jilted Valkyrie
   See LICENSE.
   Needs: SH4ZAM, KOSMOS Maths, HACC, Audio Lab
*/

#include "sh4der_mpeg2.h"
#include "dcv_audio.h"

#include <stdio.h>
#include <stdlib.h>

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

static void yuv420_to_rgb(const uint8_t *y_p, const uint8_t *cb_p, const uint8_t *cr_p,
                          uint32_t w, uint32_t h, uint8_t *out_rgb) {
    uint32_t y, x;
    for (y = 0u; y < h; y++) {
        for (x = 0u; x < w; x++) {
            const uint8_t yv = y_p[y * w + x];
            const int8_t u_s = (int8_t)((int32_t)cb_p[(y >> 1) * (w >> 1) + (x >> 1)] - HACC_YUV_CHROMA_ZERO);
            const int8_t v_s = (int8_t)((int32_t)cr_p[(y >> 1) * (w >> 1) + (x >> 1)] - HACC_YUV_CHROMA_ZERO);
            uint8_t *d = out_rgb + (y * w + x) * 3u;
            hacc_yuv_ref_rgb(yv, u_s, v_s, &d[0], &d[1], &d[2]);
        }
    }
}

static int test_decode_first30(const char *m2v_path, const char *ref_yuv_path) {
    static sh4der_mpeg2_dec_t dec;
    sh4der_mpeg2_frame_t f;
    FILE *rf = NULL;
    uint8_t *ref_y = NULL, *ref_cb = NULL, *ref_cr = NULL;
    uint8_t *ref_b1_rgb = NULL, *hacc_rgb = NULL;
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
    ref_y      = (uint8_t *)malloc(y_sz);
    ref_cb     = (uint8_t *)malloc(c_sz);
    ref_cr     = (uint8_t *)malloc(c_sz);
    ref_b1_rgb = (uint8_t *)malloc(y_sz * 3u);
    hacc_rgb   = (uint8_t *)malloc(y_sz * 3u);

    while (idx < 30 && sh4der_mpeg2_decode_next(&dec, false, &f) > 0) {
        if (f.pic_type == SH4DER_MPEG2_PIC_I) cnt_i++;
        else if (f.pic_type == SH4DER_MPEG2_PIC_P) cnt_p++;
        else if (f.pic_type == SH4DER_MPEG2_PIC_B) cnt_b++;

        if (rf && ref_y && ref_cb && ref_cr &&
            fread(ref_y, 1u, y_sz, rf) == y_sz &&
            fread(ref_cb, 1u, c_sz, rf) == c_sz &&
            fread(ref_cr, 1u, c_sz, rf) == c_sz) {
            double my = mse_u8(f.y, ref_y, y_sz);
            if (my > max_y_mse) max_y_mse = my;
            if (idx == 1 && ref_b1_rgb) {
                yuv420_to_rgb(ref_y, ref_cb, ref_cr, 320u, 240u, ref_b1_rgb);
            }
        }
        idx++;
    }
    if (rf) fclose(rf);
    free(ref_y); free(ref_cb); free(ref_cr);

    if (max_y_mse > 4.0) {
        printf("FAIL: max_y_mse=%.2f exceeds 4.0\n", max_y_mse);
        fail = 1;
    }

    sh4der_mpeg2_seek_byte(&dec, 0u);
    {
        int gpu_b_seen = 0, tries = 0;
        while (tries < 10 && sh4der_mpeg2_decode_next(&dec, true, &f) > 0) {
            if (f.is_gpu_bframe) {
                double rgb_mse = 0.0;
                sh4der_mpeg2_hacc_bframe_ref_rgb(&dec, &f, hacc_rgb);
                if (ref_b1_rgb) {
                    rgb_mse = mse_u8(hacc_rgb, ref_b1_rgb, y_sz * 3u);
                }
                printf("  GPU B-frame #%lu: mbs=%lu pos=%lu neg=%lu intra=%lu RGB_MSE=%.2f\n",
                       (unsigned long)f.frame_index, (unsigned long)f.mb_count,
                       (unsigned long)f.pos_blk_count, (unsigned long)f.neg_blk_count,
                       (unsigned long)f.intra_blk_count, rgb_mse);
                if (ref_b1_rgb && rgb_mse > 45.0) {
                    fail = 1;
                }
                gpu_b_seen = 1;
                break;
            }
            tries++;
        }
        if (!gpu_b_seen) fail = 1;
    }

    free(ref_b1_rgb);
    free(hacc_rgb);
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
    uint32_t sw_popped = 0u, gpu_popped = 0u, gpu_b_seen = 0u;
    uint32_t max_fill = 0u;
    uint8_t *hacc_rgb = NULL;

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

    cfg.ram_budget_bytes = 2u * 1024u * 1024u;
    cfg.max_frames = 0u;
    cfg.preroll_pct = 50u;
    cfg.decode_budget_us = 14000u;
    if (sh4der_mpeg2_ring_init(&ring, &cfg) != 0 || !ring.enabled) {
        sh4der_mpeg2_free(&dec);
        printf("FAIL: test_ring_buffer init 2MB failed\n");
        return 1;
    }

    /* 2. SH-4 YUV look-ahead (60 frames through 2 MB ring) */
    sh4der_mpeg2_ring_preroll(&ring, &dec, false, 0u);
    max_fill = sh4der_mpeg2_ring_fill_pct(&ring);
    if (sh4der_mpeg2_ring_queued(&ring) < 4u || max_fill < 40u) {
        printf("FAIL: test_ring_buffer SW preroll q=%lu fill=%lu\n",
               (unsigned long)sh4der_mpeg2_ring_queued(&ring), (unsigned long)max_fill);
        sh4der_mpeg2_ring_free(&ring);
        sh4der_mpeg2_free(&dec);
        return 1;
    }
    while (sw_popped < 60u) {
        while (sh4der_mpeg2_ring_can_accept(&ring, &dec, false)) {
            if (sh4der_mpeg2_ring_decode_one(&ring, &dec, false) <= 0) break;
        }
        if (sh4der_mpeg2_ring_pop(&ring, &f, &handle) <= 0) break;
        if (!f.y || !f.cb || !f.cr || f.stream_byte_off == 0u) {
            printf("FAIL: test_ring_buffer SW popped invalid frame #%lu\n", (unsigned long)sw_popped);
            sh4der_mpeg2_ring_free(&ring);
            sh4der_mpeg2_free(&dec);
            return 1;
        }
        sh4der_mpeg2_ring_release(&ring, handle);
        sw_popped++;
    }

    /* 3. Mid-stream reset & switch to Hybrid HACC GPU B-frames (35 frames) */
    sh4der_mpeg2_ring_reset(&ring);
    sh4der_mpeg2_seek_byte(&dec, 0u);
    sh4der_mpeg2_ring_preroll(&ring, &dec, true, 0u);
    hacc_rgb = (uint8_t *)malloc(320u * 240u * 3u);
    while (gpu_popped < 35u) {
        while (sh4der_mpeg2_ring_can_accept(&ring, &dec, true)) {
            if (sh4der_mpeg2_ring_decode_one(&ring, &dec, true) <= 0) break;
        }
        if (sh4der_mpeg2_ring_pop(&ring, &f, &handle) <= 0) break;
        if (f.is_gpu_bframe && hacc_rgb) {
            if (!f.fwd_y || !f.bwd_y) {
                printf("FAIL: test_ring_buffer GPU B-frame missing buffered refs\n");
                free(hacc_rgb);
                sh4der_mpeg2_ring_free(&ring);
                sh4der_mpeg2_free(&dec);
                return 1;
            }
            sh4der_mpeg2_hacc_bframe_ref_rgb(&dec, &f, hacc_rgb);
            gpu_b_seen++;
        }
        sh4der_mpeg2_ring_release(&ring, handle);
        gpu_popped++;
    }
    free(hacc_rgb);
    sh4der_mpeg2_ring_free(&ring);
    sh4der_mpeg2_free(&dec);

    if (sw_popped < 60u || gpu_popped < 35u || gpu_b_seen == 0u) {
        printf("FAIL: test_ring_buffer counts sw=%lu gpu=%lu gpu_b=%lu\n",
               (unsigned long)sw_popped, (unsigned long)gpu_popped, (unsigned long)gpu_b_seen);
        return 1;
    }
    printf("PASS: test_ring_buffer (opt-out ok, SW=%lu fill=%lu%%, GPU=%lu B=%lu)\n",
           (unsigned long)sw_popped, (unsigned long)max_fill,
           (unsigned long)gpu_popped, (unsigned long)gpu_b_seen);
    return 0;
}

int main(int argc, char **argv) {
    const char *m2v = (argc >= 2) ? argv[1] : getenv("DCV_TEST_M2V");
    const char *ref = (argc >= 3) ? argv[2] : getenv("DCV_REF_YUV");
    int errs = 0;

    errs += test_idct_dc();
    errs += test_ksma_kernels();
    errs += test_audio_modes();
    errs += test_playlist_parser();
    errs += test_decode_first30(m2v, ref);
    errs += test_ring_buffer(m2v);

    if (errs != 0) {
        printf("AVCAST HOST TEST FAILED (%d errors)\n", errs);
        return 1;
    }
    printf("ALL AVCAST HOST TESTS PASSED.\n");
    return 0;
}
