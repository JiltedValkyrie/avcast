# AVCast

Hybrid **SH-4 + PowerVR2/HACC** video codec layer and reference player for the Sega Dreamcast, with **Audio Lab** 3-mode spatial output (**Stereo**, **Pro Logic II**, and **Binaural Headphones**).

Designed to be readable by humans **and** unambiguous for AI coding agents helping developers integrate or add Dreamcast video codecs.

---

## How It Works

```text
  .m2v (MPEG-2 I/P/B)                .wav (16-bit PCM stereo)
         │                                     │
         ▼                                     ▼
  sh4der_mpeg2_dec.c                  dcv_audio.c (Audio Lab)
  ├─ ksma_idct8x8 (XMTRX/FTRV)        ├─ AL_OUTPUT_STEREO (passthrough)
  ├─ ksma_mc_yuv420_mb (SWAR/PREF)    ├─ AL_OUTPUT_PLII_RECEIVER (al_pl2.h)
  └─ residual RGB565 block atlas      └─ AL_OUTPUT_HEADPHONES_BINAURAL
         │                                 (al_binaural.h: Woodworth ITD +
         ▼                                  ILD crossfeed + head-shadow LPF)
  sh4der_mpeg2_pvr.c                           │
  ├─ I/P frames -> PVR_TA_YUV_CONV             ▼
  │  via shz_sq_memcpy32()               AICA snd_stream
  └─ B-frames -> Holly bilinear YUV422
     + RGB565 pos add + HACC INV->ADD->INV
```

---

## Quickstart & Suggested Setup

### 1. External Dependencies

`AVCast` calls these libraries by include path (none are copied into this repo):

| Key in `config/config.local` | Library | Purpose |
|---|---|---|
| `KOS_BASE` | KallistiOS (`-m4-single`) | Dreamcast OS, PVR2, AICA `snd_stream`, SQ lock |
| `SH4ZAM_DIR` | SH4ZAM | `shz_xmtrx_*`, `shz_vec4_*`, `shz_sq_memcpy32`, `shz_invf_fsrra`, `SHZ_PREFETCH` |
| `KOSMATHS_DIR` | KOSMOS Maths (`kosmaths`) | `ksma_idct8x8.h`, `ksma_block2d.h`, `ksma_fill.h`, `ksma_xmtrx.h` |
| `SH4DER_PVR_DIR` | SH4DER-PVR | `sh4der_pvrx` scene/wait hooks, `sh4der_sqsend` |
| `HACC_DIR` | HACC | `hacc_sq_rect`, `hacc_alu_t`, `hacc_yuv_ref_rgb`, `hacc_clamp255` |
| `AUDIO_LAB_DIR` | Audio Lab | `al_binaural.h` (3-mode spatial cues), `al_pl2.h` (Hilbert matrix surround) |
| `MKDCDISC` | `mkdcdisc` | Unpadded GDEmu CDI builder (`-N`) |

### 2. Clone Dependencies & Configure Local Paths

```bash
git clone https://github.com/gyrovorbis/sh4zam.git
git clone https://github.com/JiltedValkyrie/kosmaths.git
git clone https://github.com/JiltedValkyrie/SH4DER-PVR.git
git clone https://github.com/JiltedValkyrie/HACC.git
git clone https://github.com/JiltedValkyrie/audio-lab.git
```

```bash
cp config/config.example.cfg config/config.local
```

Edit `config/config.local` with your local checkout paths. This file is git-ignored.

### 3. Convert a Video

```bash
python3 tools/convert_mpeg2_dc.py path/to/video.mp4 \
  --out-dir assets/videos \
  --name my_clip \
  --width 320 --height 240 --fps 25
```

This creates:
- `my_clip.m2v` — progressive MPEG-2 elementary stream (`IBBPBBP` GOP)
- `my_clip.wav` — 22050 Hz 16-bit LE stereo PCM audio
- `playlist.txt` — pipe-delimited manifest

### 4. Build & Verify

```bash
python3 tools/build.py
```

`tools/build.py` runs four gates in order:
1. **Forbidden-call gate** — confirms zero `sq_cpy`, `memcpy`, `memmove`, `memset`, `pvr_prim`, or `<math.h>` calls.
2. **Host verification** (`gcc -O2 -Wall -Wextra -Werror`) — tests `ksma_idct8x8`, `ksma_mc_block_u8`, Audio Lab (`STEREO`, `PLII`, `BINAURAL HP`), playlist parser, and 30-frame MPEG-2 + HACC B-frame MSE against `ffmpeg`.
3. **Dreamcast ELF** (`kos-cc -O3 -m4-single`) — outputs `build/kos-player/avcast_player.elf` and verifies `ELF32` / `SuperH SH`.
4. **Unpadded GDEmu CDI** (`mkdcdisc -N`) — outputs `build/kos-player/avcast_player.cdi` (< 350 MB).

---

## Minimal Integration Guide (C Developers & Agents)

### Video (`include/sh4der_mpeg2.h`)

```c
sh4der_mpeg2_dec_t dec;
sh4der_mpeg2_pvr_t pvr;
sh4der_mpeg2_frame_t frame;

sh4der_mpeg2_init(&dec);
sh4der_mpeg2_open_file(&dec, "/cd/VIDEOS/CLIP.M2V");

if (sh4der_mpeg2_decode_next(&dec, true /* gpu_bframe_mode */, &frame) > 0) {
    sh4der_mpeg2_pvr_init(&pvr, frame.width, frame.height);
    sh4der_mpeg2_pvr_upload_frame(&pvr, &dec, &frame);
}

/* Inside render loop (requires autosort_disabled = 1 in pvr_init_params_t): */
sh4der_pvrx_scene_begin();

pvr_list_begin(PVR_LIST_OP_POLY);
sh4der_mpeg2_pvr_draw_op(&pvr, &frame, 0.0f, 0.0f, 640.0f, 480.0f);
pvr_list_finish();

pvr_list_begin(PVR_LIST_TR_POLY);
sh4der_mpeg2_pvr_draw_tr(&pvr, &frame, SH4DER_MPEG2_MODE_HYBRID_HACC,
                         0.0f, 0.0f, 640.0f, 480.0f);
pvr_list_finish();

sh4der_pvrx_scene_finish();
```

### Optional RAM-Budgeted Look-Ahead Buffer (`sh4der_mpeg2_ring_t`) + VRAM Streaming Ring

Look-ahead buffering is **strictly optional** — calling `sh4der_mpeg2_decode_next()` directly uses zero extra RAM. In the Dreamcast player, frames stream **VRAM-first** through a multi-slot YUV422 texture ring (`sh4der_mpeg2_pvr_t`, auto-sized from `pvr_mem_available()`) with double-buffered Hybrid HACC atlases for true TA/CORE overlap (`pvr_wait_ready()` only, never `pvr_wait_render_done()` per frame). `sh4der_mpeg2_ring_t` adds an optional 32-byte-aligned **Main-RAM overflow ring** sized by **available RAM**, not seconds (since `320x240` YUV420 is `112.5 KB/frame` while `640x480` is `450 KB/frame`).

| `ram_budget_bytes` | Recommended Use | Approx. `320x240` Capacity |
|---|---|---|
| `0` | Direct 1-frame decode (lowest RAM, zero pre-roll) | 0 frames |
| `1.5 - 2.5 MB` | Embedded cutscenes inside a memory-tight DC game | ~13 - 22 frames |
| `5 - 8 MB` | Dedicated player on stock 16 MB Dreamcast | ~45 - 70 frames (~2 - 3 s) |
| `query_ram_budget(3MB, 0)` | Auto-scales on 32 MB modded Dreamcasts | Available RAM − 3 MB |

```c
sh4der_mpeg2_ring_t ring;
sh4der_mpeg2_ring_cfg_t rcfg = {
    .ram_budget_bytes = sh4der_mpeg2_ring_query_ram_budget(3u * 1024u * 1024u,
                                                           8u * 1024u * 1024u),
    .max_frames       = 0u,
    .preroll_pct      = 45u,    /* 35..60% fill on Play/Seek before audio starts */
    .decode_budget_us = 14000u  /* max CPU us/tick spent decoding ahead */
};
sh4der_mpeg2_ring_init(&ring, &rcfg);
sh4der_mpeg2_ring_preroll(&ring, &dec, gpu_b, 650000u);
```

In the reference player, the timeline scrubber renders a **YouTube-style grey buffer bar** past the cyan playhead showing how far ahead the ring is buffered.

### Audio Lab (`include/dcv_audio.h`)

```c
dcv_audio_dsp_t audio;
dcv_audio_init(&audio, 22050u, AL_OUTPUT_STEREO);

/* Switch live at any time: */
dcv_audio_set_mode(&audio, AL_OUTPUT_PLII_RECEIVER);
/* or: */
dcv_audio_set_mode(&audio, AL_OUTPUT_HEADPHONES_BINAURAL);

/* Inside snd_stream callback for interleaved 16-bit signed stereo PCM: */
dcv_audio_process_i16(&audio, (int16_t *)buf, bytes_read / 4u);

/* Call on seek or track switch to clear Hilbert/ITD/LPF state: */
dcv_audio_reset(&audio);
```

---

## Audio Lab Output Modes

| Mode | Enum | Best For | Behavior |
|---|---|---|---|
| **Stereo** | `AL_OUTPUT_STEREO` | TV / 2.0 speakers | Bit-exact passthrough (0% CPU). |
| **Pro Logic II** | `AL_OUTPUT_PLII_RECEIVER` | AV receiver / surround decoder | Encodes Mid/Side into `al_pl2.h` Hilbert-shifted `Lt/Rt`. Balanced mono stays centered. |
| **Binaural HP** | `AL_OUTPUT_HEADPHONES_BINAURAL` | Stereo headphones | Models virtual ±30° studio speakers using `al_binaural.h` Woodworth ITD delay, ILD crossfeed, and 1-pole head-shadow LPF. |

---

## Video Pipeline Modes

| Mode | Enum | Notes |
|---|---|---|
| **Hybrid HACC** | `SH4DER_MPEG2_MODE_HYBRID_HACC` | I/P on SH-4 via `PVR_TA_YUV_CONV`; B-frames reconstructed by Holly/HACC. |
| **Hybrid HACC+POST** | `SH4DER_MPEG2_MODE_HYBRID_HACC_POST` | Same as Hybrid HACC plus an `ACC2` secondary-register post pass. |
| **SH-4 YUV** | `SH4DER_MPEG2_MODE_SH4_YUV` | Full software I/P/B decode on SH-4 for A/B quality comparison. |

---

## Player Controls & `PLAYLIST.TXT`

### `VIDEOS/PLAYLIST.TXT` format (pipe-delimited)

```text
# title|m2v_path|wav_path|width|height|fps|duration_sec
DBZ - Linkin Park: Somewhere I Belong|DBZ_LP.M2V|DBZ_LP.WAV|320|240|25|213
```

### Controller

| Input | Playlist Screen | Playback Screen |
|---|---|---|
| `A` / `START` | Play selected video | Play / Pause |
| `B` | — | Stop / Return to playlist |
| `D-Pad UP / DOWN` | Select video | `UP`: Cycle Audio Mode, `DOWN`: Cycle Loop Mode |
| `D-Pad LEFT / RIGHT` | Cycle Audio Mode (`STEREO` / `PRO LOGIC II` / `BINAURAL HP`) | Seek −/+ 2.5% |
| `Y` | Cycle Video Mode | Cycle Video Mode live |
| `X` | Cycle Loop Mode (`OFF` / `ONE` / `ALL`) | Toggle HUD |
| `L / R Trigger` | — | Previous / Next video |
| `Analog Stick Y` | — | Master Volume |
| `START+A+B+X+Y` | Quit | Quit |

---

## Agent Rules for Implementing or Adding a New Codec

If you are an AI agent working in this repository or helping someone integrate a codec:

1. **Zero forbidden calls:** Never call `sq_cpy()`, `memcpy()`, `memmove()`, `memset()`, `pvr_prim()`, or `#include <math.h>` in `include/`, `src/`, or `tests/`. Use SH4ZAM (`shz_*`), KOSMOS Maths (`ksma_*`), SH4DER-PVR (`sh4der_*`), HACC (`hacc_*`), and Audio Lab (`al_*`).
2. **Put reusable fast math in `kosmaths`:** If a block/IDCT/color/filter kernel does not exist in SH4ZAM or `kosmaths`, add it as a header in `kosmaths` (`ksma_<topic>.h`), never hand-rolled inline in the codec.
3. **Never pass `x * x` to `shz_invf_fsrra()`:** `shz_invf_fsrra(x)` already computes `1 / |x|` via `fsrra(x * x)`.
4. **Dreamcast Store Queues & PVR2:**
   - Wrap `shz_sq_memcpy32()` with `sq_lock(phys_dst)` / `sq_unlock()`.
   - Set `autosort_disabled = 1` in `pvr_init_params_t` so pre-sorted `TR_POLY` HACC passes execute in exact depth order.
   - Always pass `-N` to `mkdcdisc` so GDEmu CDIs stay compact (~50 MB, not 700 MB).
5. **Host-test first, hardware honesty always:** Add host tests for every new codec/DSP kernel in `tests/host_test.c` and pass `python3 tools/build.py`. Never claim a Dreamcast ELF or CDI has run on hardware until booted on a physical Dreamcast/GDEmu.
6. **Follow the `sh4der_mpeg2` contract for new codecs:** Place new codecs under `include/sh4der_<codec>.h` and `src/<codec>/` exposing `init`, `open_file`/`open_mem`, `decode_next`, `seek_byte`, `close`, `free`, and PVR `upload_frame` / `draw_op` / `draw_tr`.

---

## Status

- Host verification suite: **PASS** (MPEG-2 30-frame `max_y_mse=0.02`, HACC GPU B-frame `RGB_MSE=0.69`, Audio Lab Stereo/PLII/Binaural verified).
- Dreamcast ELF & GDEmu CDI: **NOT RUN** on physical hardware yet.

## License

MIT License. See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
