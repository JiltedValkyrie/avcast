# AVCast

Single-route, silicon-tuned **SH-4 + PowerVR2** video codec layer and reference media player for the Sega Dreamcast, with **Audio Lab** 3-mode spatial output (**Stereo**, **Pro Logic II**, and **Binaural Headphones**).

Designed to be readable by humans **and** unambiguous for AI coding agents helping developers integrate or add Dreamcast video codecs — with **one** proven fastest delivery path and all slower experimental routes permanently removed.

---

## Winning Silicon Architecture

Every codec in AVCast feeds the **same single PowerVR2 delivery pipeline**:

```text
  .M2V (MPEG-2) / .MPG (MPEG-1 1/4) / .MP4 (H.264)      .WAV / MP2 / AAC
                         │                                      │
                         ▼                                      ▼
          SH-4 Planar YUV420 Decode                   dcv_audio.c (Audio Lab)
          ├─ MPEG-2: ksma_idct8x8_int32() (1.5x)      ├─ AL_OUTPUT_STEREO (0% CPU)
          ├─ MPEG-1: ksma_idct2x2_q4_regs() (1/4)     ├─ AL_OUTPUT_PLII_RECEIVER
          └─ H.264:  shift-add 6-reg qpel (1.7x)      └─ AL_OUTPUT_HEADPHONES_BINAURAL
                         │                                      │
                         ▼                                      ▼
           Holly PVR_TA_YUV_CONV Hardware FIFO            AICA snd_stream
           (row-packed via shz_sq_memcpy32(), NEVER sq_cpy / NEVER PVR-DMA CH0)
                         │
                         ▼
         Multi-Slot X32_STRIDE VRAM YUV422 Ring
         (auto-sized from pvr_mem_available(); zero-copy display queue)
                         │
                         ▼
       1× OP_POLY Video Quad (4 vertices, full YUV422 bilinear)
       + optional 2-quad viewport-scoped ACC2 Post-FX pass (TR_POLY)
```

### Why One Route? (Dreamcast Silicon Shootout)

AVCast's pipeline was chosen by direct Dreamcast silicon shootout across 5 stages (`TA ERRS: 0 0 0 0 0 0`):

| Stage / Component | Measurement | Decision |
|---|---|---|
| **MPEG-2 `320×240` (`DC2027.M2V`)** | `IO=0.6ms`, `VDEC=26.2ms` (pre-`int32`), `PK+SQ=2.4ms`, `GPU=6.4ms` | **Primary 25–30+ FPS codec** (`~18.6ms` VDEC after `ksma_idct8x8_int32`) |
| **MPEG-1 `1080p→480×270` (`SG1_P90.MPG`)** | `IO=4.5ms`, `VDEC=96.7ms`, `ADEC=6.6ms`, `PK+SQ=4.1ms`, `GPU=6.3ms` | Plays raw 1080p streams via 1/4-scale `Q4` decode (~8–10 FPS); transcode to `320×240`/`480×270` for 24–30 FPS |
| **H.264 `640×480` (`SG1_S7.MP4`)** | `IO=5.0ms`, `VDEC=149.5ms`, `ADEC=3.8ms`, `PK+SQ=8.8ms`, `GPU=6.5ms` | 100% SH-4 CPU-bound (`VDEC` is 86% of frame time); transcode to `320×240` MPEG-2 for smooth 24–30 FPS |
| **Delivery: `1× OP_POLY` YUV422 quad** | `SQ=0.5ms`, `GPU=6.4ms` (4 verts) | **KEPT (single winner)** — full YUV422 quality, zero RGB565 atlases, max VRAM ring slots |
| **Delivery: Per-MB RGB565 residual atlases** | `GPU=13.0ms` (1,625 verts, 406 spans, 2.25 MB VRAM) | **PRUNED** — slowest overall, 2× GPU cost |
| **Delivery: GPU B-frame RTT reconstruction** | `GPU=10.3ms` (987 verts, RGB565 degradation) | **PRUNED** — beaten by direct `1× OP_POLY` YUV422 + `int32` IDCT + CPU/GPU overlap |
| **SH-4 `ksma_idct8x8_int32()`** | `23.0ms → 15.4ms` @ `320×240` (**`1.50×`**, `-7.6ms`, `≤ 1 LSB`) | **PROMOTED** into `kosmaths` (`ksma_idct8x8.h`) and wired into MPEG-2 |
| **SH-4 H.264 6-tap qpel (shift-add, 6-reg ring)** | `50.5ms → 29.8ms` @ `640×480` (**`1.70×`**, `-20.7ms`, bit-exact) | **WIRED** into `tools/build_ffmpeg.py` (`libavcodec/h264qpel_template.c`) |
| **Optional ACC2 Post-FX (`SH4DER_MPEG2_MODE_YUV_ACC2`)** | 2 viewport-scoped `TR_POLY` quads (ACC2 filmic lift) | **KEPT** live-toggleable Post-FX pass on top of the 1-quad YUV422 frame |
| **Async RTT + Wide Tilecut** | `320×240`: `4.1ms → 1.8ms` (1L), `8.2ms → 5.8ms` (4L), **96.4% GPU hidden** | Available via `sh4der_pvrx` tilecut when adding custom PVR RTT post passes |

### Recommended Encoding Targets for Dreamcast

| Target | Codec | Resolution / FPS | Audio | Expected Playback |
|---|---|---|---|---|
| **Best quality / full-length movies** | MPEG-2 (`.m2v`) | `320×240` or `480×270`, `24–30 fps`, `800–1500 kbps` | `.wav` 22050 Hz or 44100 Hz stereo PCM16 | Smooth 24–30 FPS with look-ahead VRAM + RAM ring |
| **Widescreen 16:9 native** | MPEG-2 (`.m2v`) | `384×216` or `448×252`, `24 fps` | `.wav` 22050–44100 Hz stereo | Smooth 24 FPS (auto-letterboxed to 4:3) |
| **H.264 / MP4 direct** | H.264 Baseline/Main (`.mp4`) | `≤ 320×240`, `24 fps`, `-tune fastdecode` | AAC-LC stereo | Best-effort SH-4 software decode (`640×480` H.264 exceeds 200 MHz SH-4 budget at ~6–8 FPS) |

---

## Quickstart & Suggested Setup

### 1. External Dependencies

`AVCast` references these libraries by include path (none are vendored into this repo):

| Key in `config/config.local` | Library | Purpose |
|---|---|---|
| `KOS_BASE` | KallistiOS (`-m4-single`) | Dreamcast OS, PVR2, AICA `snd_stream`, SQ lock |
| `SH4ZAM_DIR` | SH4ZAM | `shz_sq_memcpy32`, `shz_invf_fsrra`, `shz_clampf`, `SHZ_PREFETCH` |
| `SH4ZAM_LIB` | Optional matching static archive | Dreamcast override for the installed KOS port |
| `KOSMATHS_DIR` | KOSMOS Maths (`kosmaths`) | `ksma_idct8x8_int32`, `ksma_idct2x2_q4_regs`, `ksma_block2d.h`, `ksma_fill.h`, `ksma_pcm.h`, `ksma_sqsend.h` |
| `SH4DER_PVR_DIR` | SH4DER-PVR | `sh4der_pvrx` scene/wait/TA-error hooks, `sh4der_sqsend`, `sh4der_fault` |
| `HACC_DIR` | HACC | `hacc_sq_rect`, `hacc_alu_t` (ACC2 post pass), Saira Bold 20px font |
| `AUDIO_LAB_DIR` | Audio Lab | `al_binaural.h` (3-mode spatial cues), `al_pl2.h` (Hilbert matrix surround) |
| `MKDCDISC` | `mkdcdisc` | Unpadded GDEmu CDI builder (`-N`) |

### 2. Fetch Dependencies & Configure Local Paths

Dreamcast builds link the complete installed SH4ZAM port with `-lsh4zam`. For a pinned
external build, set both `SH4ZAM_DIR` and `SH4ZAM_LIB` to matching headers and a complete
Dreamcast archive. The host tests use `SH4ZAM_DIR` for their software implementation.
Keep the external archive built with the configured KOS FPU ABI.

```bash
# Full setup (all libs + minimal host & Dreamcast FFmpeg for .MP4 / MP2 / AAC)
python3 tools/setup_deps.py --build-ffmpeg

# Native MPEG-2 only (skip FFmpeg)
python3 tools/setup_deps.py --no-ffmpeg

# Check installed dependencies and FFmpeg libs
python3 tools/setup_deps.py --check
```

### Build Flags & Toolchain Guardrails

Keep these Dreamcast rules in check so builds never fail unexpectedly:

- **Windows MSYS2 shell:** Always run with `MSYSTEM=MINGW64` and `/mingw64/bin` in `PATH` — otherwise KallistiOS falls back to `-m4-single-only`.
- **ABI flag:** KallistiOS **must** be built with `-m4-single` (never `-m4-single-only`). Both `tools/build.py` and `tools/build_ffmpeg.py` assert this automatically.
- **Cross-compiling FFmpeg with `kos-cc`:** Always pass `--extra-ldflags=""`. `kos-cc` already injects `$KOS_LDFLAGS`; passing it again duplicates `shlelf.xc` and fails `ld`.
- **Dreamcast FFmpeg patches:** `tools/build_ffmpeg.py` automatically trims FFmpeg 7.1's 16.7 MB FFT static tables to 4096-point float-only (`--rebuild-tx`) and applies the `1.70×` shift-add 6-register H.264 qpel kernel (`--rebuild-qpel`).
- **Never use PVR-DMA / DMAC CH0 alongside GD-ROM:** Channel 0 DDT shares arbitration with GD-ROM reads and hangs on disc I/O. Always use Store Queues (`sq_lock` + `shz_sq_memcpy32`) for `PVR_TA_YUV_CONV` and TA vertex submission (`dma_enabled = 0`).

### 3. Add Your Videos (One-Line Playlist Builder)

Drop any `.mp4`, `.mkv`, `.mov`, `.avi`, `.webm`, `.mpg`, or `.m2v` files into the gitignored **`videos_in/`** folder and run one command:

```bash
# Convert everything in videos_in/ into Dreamcast's 33.3 ms budget & build PLAYLIST.TXT
python3 tools/prepare_videos.py

# Or pass specific files directly (append to existing playlist, or pick a codec):
python3 tools/prepare_videos.py path/to/clip1.mp4 path/to/movie.mkv
python3 tools/prepare_videos.py --codec mp4 --append path/to/intro.mp4
```

`tools/prepare_videos.py` automatically probes each video with `ffprobe`, fixes anamorphic aspect ratios (`setsar=1`), caps resolution, FPS, and bitrate to fit Dreamcast's **33.3 ms (30 fps)** frame cycle, writes ISO-9660-safe filenames into `assets/videos/`, and generates `assets/videos/PLAYLIST.TXT` (originals in `videos_in/` are never modified).

*(For manual single-clip `.m2v` + `.wav` conversion, `tools/convert_mpeg2_dc.py --stem my_clip` is also available.)*

### Supported Formats & Modular Codec Architecture

Every video and audio codec lives in its own file and is wired through the **master codec registry** (`include/dcv_codec.h` + `src/codecs/dcv_codec.c`). Inactive codecs are allocated on demand and freed on close (zero resident RAM when closed), and you can link **only** the codecs your project needs:

```bash
# Minimal low-RAM build (native MPEG-2 + WAV only, zero FFmpeg linked)
python3 tools/build.py --vcodecs mpeg2 --acodecs wav

# Full multi-codec build (default)
python3 tools/build.py --vcodecs all --acodecs all
```

| Type | Codec File | Flag | Notes |
|---|---|---|---|
| Video | `src/codecs/video/dcv_vcodec_mpeg2.c` | `DCV_ENABLE_VCODEC_MPEG2` | `.M2V` native SH-4 (`ksma_idct8x8_int32`) with VRAM YUV422 ring & optional RAM overflow ring. |
| Video | `src/codecs/video/dcv_vcodec_mpeg1.c` | `DCV_ENABLE_VCODEC_MPEG1` | `.MPG`/`.MPEG` native MPEG-PS + MPEG-1 with **1080p → 480×270 1/4-scale** & fast 2×2 IDCT. |
| Video | `src/codecs/video/dcv_vcodec_mp4.c` | `DCV_ENABLE_VCODEC_MP4` | `.MP4`/`.MOV` H.264 via minimal static FFmpeg (Dreamcast shift-add 6-tap qpel + dynamic `Q0..Q3`). |
| Audio | `src/codecs/audio/dcv_acodec_wav.c` | `DCV_ENABLE_ACODEC_WAV` | `.WAV` PCM16 sidecar with 64 KB heap read-ahead cache. |
| Audio | `src/codecs/audio/dcv_acodec_mp2.c` | `DCV_ENABLE_ACODEC_MP2` | Embedded MP2 stream decoder via minimal static FFmpeg. |
| Audio | `src/codecs/audio/dcv_acodec_aac.c` | `DCV_ENABLE_ACODEC_AAC` | Embedded AAC-LC stream decoder via minimal static FFmpeg. |

**Reference Player UI:**
- **Retained, dirty-tracked 2000s glass HUD** (`dcv_hud.c`) — only rebuilds the specific vertex layer (letterbox, static chrome, scrubber, stats, toast) when its inputs change.
- **Unified Play/Pause button** that swaps Play ↔ Pause icons on toggle (main UI & fullscreen mini-HUD) and automatic 4:3 letterboxing for any aspect ratio.
- **8 glossy color themes:** `Blue`, `Orange`, `Emerald`, `Crimson`, `Violet`, `Teal`, `Gold`, `Mono`.
- **Dreamcast VMU save/load:** persists selected theme, last played track, loop/audio modes, and user-saved per-video playback bookmarks (`/vmu/<port><unit>/AVCAST`).
- **Live VMU 48×32 LCD readout:** smooth-scrolling video title marquee, Play/Pause icon, elapsed timestamp, time remaining, and mini progress bar.

### 4. Build & Verify

```bash
python3 tools/build.py
```

`tools/build.py` runs four gates in order:
1. **Forbidden-call gate** — confirms zero `sq_cpy`, `memcpy`, `memmove`, `memset`, `pvr_prim`, or `<math.h>` calls.
2. **Host verification** (`gcc -O2 -Wall -Wextra -Werror`) — tests `ksma_idct8x8_int32` (`≤ 1 LSB` vs `ksma_idct8x8`), `ksma_mc_block_u8`, Audio Lab (`STEREO`, `PLII`, `BINAURAL HP`), retained HUD dirty layers, VMU state/LCD, playlist parser, and 30-frame MPEG-2 MSE against `ffmpeg`.
3. **Dreamcast ELF** (`kos-cc -O3 -m4-single`) — outputs `build/kos-player/avcast_player.elf` and verifies `ELF32` / `SuperH SH`.
4. **Unpadded GDEmu CDI** (`mkdcdisc -N`) — outputs `build/kos-player/avcast_player.cdi`.

---

## Minimal Integration Guide (C Developers & Agents)

### Video (`include/sh4der_mpeg2.h`)

```c
/* Allocate dec statically or on the heap (~132 KB bitstream buffer). */
static sh4der_mpeg2_dec_t dec;
static sh4der_mpeg2_pvr_t pvr;
sh4der_mpeg2_frame_t frame;

sh4der_mpeg2_init(&dec);
sh4der_mpeg2_open_file(&dec, "/cd/VIDEOS/CLIP.M2V");

if (sh4der_mpeg2_decode_next(&dec, &frame) > 0) {
    sh4der_mpeg2_pvr_init(&pvr, frame.width, frame.height);
    sh4der_mpeg2_pvr_upload_frame(&pvr, &frame);
}

/* Inside render loop (requires autosort_disabled = 1, dma_enabled = 0): */
pvr_wait_ready();
sh4der_pvrx_scene_begin();

pvr_list_begin(PVR_LIST_OP_POLY);
sh4der_mpeg2_pvr_draw_op(&pvr, &frame, 0.0f, 0.0f, 640.0f, 480.0f);
pvr_list_finish();

pvr_list_begin(PVR_LIST_TR_POLY);
sh4der_mpeg2_pvr_draw_tr(&pvr, SH4DER_MPEG2_MODE_SH4_YUV, 0.0f, 0.0f, 640.0f, 480.0f);
pvr_list_finish();

sh4der_pvrx_scene_finish();
```

### Optional RAM-Budgeted Look-Ahead Buffer (`sh4der_mpeg2_ring_t`) + VRAM Streaming Ring

Look-ahead buffering is **strictly optional** — calling `sh4der_mpeg2_decode_next()` directly uses zero extra RAM. In the Dreamcast player, frames stream **VRAM-first** through a multi-slot `X32_STRIDE` YUV422 texture ring (`sh4der_mpeg2_pvr_t`, auto-sized from `pvr_mem_available()`) with zero per-frame `pvr_wait_render_done()` stalls (`pvr_wait_ready()` + `ASIC_EVT_PVR_YUV_DONE` / `ASIC_EVT_PVR_RENDERDONE_TSP` slot ownership only). `sh4der_mpeg2_ring_t` adds an optional 32-byte-aligned **Main-RAM overflow ring** sized by **available RAM**, not seconds (`320×240` YUV420 is `112.5 KB/frame`, `640×480` is `450 KB/frame`).

| `ram_budget_bytes` | Recommended Use | Approx. `320×240` Capacity |
|---|---|---|
| `0` | Direct 1-frame decode (lowest RAM, zero pre-roll) | 0 frames |
| `1.5 - 2.5 MB` | Embedded cutscenes inside a memory-tight DC game | ~13 - 22 frames |
| `5 - 8 MB` | Dedicated player on stock 16 MB Dreamcast | ~45 - 70 frames (~2 - 3 s) |
| `sh4der_mpeg2_ring_query_ram_budget(3MB, 0)` | Auto-scales on 32 MB modded Dreamcasts | Available RAM − 3 MB |

```c
/* Allocate ring statically or on the heap (~28 KB slot/alloc tables). */
static sh4der_mpeg2_ring_t ring;
sh4der_mpeg2_ring_cfg_t rcfg = {
    .ram_budget_bytes = sh4der_mpeg2_ring_query_ram_budget(3u * 1024u * 1024u,
                                                           6u * 1024u * 1024u),
    .max_frames       = 0u,
    .preroll_pct      = 35u,    /* 35..60% fill on Play/Seek before audio starts */
    .decode_budget_us = 14000u  /* max CPU us/tick spent decoding ahead */
};
sh4der_mpeg2_ring_init(&ring, &rcfg);
sh4der_mpeg2_ring_preroll(&ring, &dec, 350000u);
```

In the reference player, the timeline scrubber renders a **YouTube-style grey buffer bar** past the accent playhead showing how far ahead the VRAM + RAM rings are buffered.

### Borrowed MP4 input (`include/dcv_mp4.h`)

`dcv_mp4_open_cb` accepts an absolute-offset read callback, a borrowed context and a known
file length. Both the MP4 tables and compressed packets use this callback. Short reads are
retried. A zero return, an oversized return or a request outside the declared length fails
the read. Opening rejects metadata if any underlying read failed.

The callback destination may have any byte alignment. Disc integrations can read into their
own unaligned bounce buffer and copy to the destination through SH4ZAM. Keep the context
and its resources alive through `dcv_mp4_close`. The demuxer releases its own tables and
packet buffer. The input owner closes or frees the borrowed source after that call.

`dcv_mp4_open` retains pathname-based file ownership and uses the same parser and packet
path. Close a demuxer before reopening it. A failed packet read leaves its sample cursor in
place for a retry. Read callbacks are synchronous. All calls on one demuxer require external
serialization. The callback and context add two pointers plus a read-error flag to each
demuxer. Recompile callers after updating the public struct.
The checked SH-4 `-m4-single` layout is 1,300 bytes, including 12 bytes for the callback
fields and their padding.

The MP4 host tests exercise short reads, metadata truncation, failure recovery, seek and
out-of-range sample offsets. With a supplied MP4, the suite also compares the first 32 video
packets and timestamps from both open paths.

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

### Sample-frame clock (`include/dcv_audio_clock.h`)

`dcv_audio_clock_t` maps an unwrapped consumed-frame counter to a media timestamp. One
frame is one simultaneous sample per channel. Initialize the sample rate, current backend
counter and media origin with `dcv_audio_clock_init`, then supply observations with
`dcv_audio_clock_update`. `dcv_audio_clock_time_us` returns the last observed media position.

Pause and resume each capture the backend cursor. Frames consumed while paused are excluded
from media time. Regressing counters fail without changing state. Reinitialize at the saved
media position when a backend resets its counter, or at the new position after seeking.
Convert wrapping hardware cursors to a monotonic count before calling this API. Calls on
one clock require external serialization.

`dcv_audio_bytes_to_frames` handles cumulative encoded bytes for PCM16, PCM8 and packed
4-bit AICA ADPCM. Byte counts use the channel count and encoded sample width. Partial frames
round down. `dcv_audio_frames_to_us` avoids intermediate multiplication overflow and
saturates at `UINT64_MAX`. The clock owns no heap memory and has no hardware callbacks.
Its state contains four 64-bit counts, a 32-bit sample rate and a pause flag, totaling 40
bytes on the checked SH-4 and host ABIs.

The standalone `examples/audio_clock.c` demonstrates one second of consumed frames followed
by pause/resume. Compile it with `src/audio/dcv_audio_clock.c` and the public include path.
Production integrations supply actual consumed-frame observations from their audio backend.

The reference KOS player uses the shared PCM byte/frame conversion in its existing queue
estimate. A physical stream sample cursor still needs a KOS backend API. The public clock
does not infer actual consumption from queued bytes or wall time.

The WAV audio codec accepts mono/stereo PCM16, including PCM WAVE extensible headers. It
rejects compressed or floating WAVE before the PCM read/DSP path. AICA ADPCM playback needs
an encoded stream backend. ADPCM byte/frame accounting alone performs no decompression.

## Audio Lab Output Modes

| Mode | Enum | Best For | Behavior |
|---|---|---|---|
| **Stereo** | `AL_OUTPUT_STEREO` | TV / 2.0 speakers | Bit-exact passthrough (0% CPU). |
| **Pro Logic II** | `AL_OUTPUT_PLII_RECEIVER` | AV receiver / surround decoder | Encodes Mid/Side into `al_pl2.h` Hilbert-shifted `Lt/Rt`. Balanced mono stays centered. |
| **Binaural HP** | `AL_OUTPUT_HEADPHONES_BINAURAL` | Stereo headphones | Models virtual ±30° studio speakers using `al_binaural.h` Woodworth ITD delay, ILD crossfeed, and 1-pole head-shadow LPF. |

---

## Display Post-FX Modes

| Mode | Enum | Notes |
|---|---|---|
| **Direct YUV** | `SH4DER_MPEG2_MODE_SH4_YUV` | Single `OP_POLY` YUV422 quad (4 verts, 0 TR video quads — maximum speed). |
| **YUV + ACC2** | `SH4DER_MPEG2_MODE_YUV_ACC2` | Direct YUV422 quad plus a 2-quad viewport-scoped `ACC2` filmic lift pass. |

---

## Player Controls & `PLAYLIST.TXT`

### `VIDEOS/PLAYLIST.TXT` format (pipe-delimited)

```text
# title|media_path|wav_path|width|height|fps|duration_sec
DBZ - Linkin Park: Somewhere I Belong|DBZ_LP.M2V|DBZ_LP.WAV|320|240|25|213
```

### Controller

| Input | Main UI | Fullscreen |
|---|---|---|
| `D-Pad` | Navigate transport & action bars (press `A` on `Vol` or `Audio` to capture `Left`/`Right`) | `Left`/`Right`: Seek −/+ 2.5%, `Up`: Cycle Audio Mode |
| `A` | Activate focused button (`Stop`, `Play/Pause`, `RW`, `FF`, `Prev`, `Next`, `Vol`, `Audio`, `Full`, `PostFX`, `Loop`, `Theme`, `Save`, `Exit`) | Play / Pause |
| `B` | Release `Vol`/`Audio` capture | Return to Main UI |
| `X` | Enter Fullscreen | Toggle Mini-HUD |
| `Y` | Cycle Post-FX (`Direct YUV` / `YUV + ACC2`) | Cycle Post-FX |
| `START` | Play / Pause | Play / Pause |
| `L / R Trigger` | Previous / Next video | Previous / Next video |
| `START+A+B+X+Y` | Quit | Quit |

---

## Agent Rules for Implementing or Adding a New Codec

If you are an AI agent working in this repository or helping someone integrate a codec:

1. **Zero forbidden calls:** Never call `sq_cpy()`, `memcpy()`, `memmove()`, `memset()`, `pvr_prim()`, or `#include <math.h>` in `include/`, `src/`, or `tests/`. Use SH4ZAM (`shz_*`), KOSMOS Maths (`ksma_*`), SH4DER-PVR (`sh4der_*`), HACC (`hacc_*`), and Audio Lab (`al_*`).
2. **Use the single winning delivery route:** Decode planar YUV420 on SH-4, upload via `sh4der_mpeg2_pvr_ring_push_yuv*` / `sh4der_mpeg2_pvr_upload_yuv_strided` (`PVR_TA_YUV_CONV` + `shz_sq_memcpy32`), and draw via `sh4der_mpeg2_pvr_draw_op` (1 `OP_POLY` quad). Do **not** build RGB565 residual atlases or per-block `TR_POLY` decoders — those are proven slower on PowerVR2.
3. **Put reusable fast math in `kosmaths`:** If an IDCT/block/color/filter kernel does not exist in SH4ZAM or `kosmaths`, add it as a header in `kosmaths` (`ksma_<topic>.h`), never hand-rolled inline in the codec.
4. **Never pass `x * x` to `shz_invf_fsrra()`:** `shz_invf_fsrra(x)` already computes `1 / |x|` via `fsrra(x * x)`.
5. **Dreamcast Store Queues & PVR2:**
   - Wrap `shz_sq_memcpy32()` with `sq_lock(phys_dst)` / `sq_unlock()`.
   - Keep `dma_enabled = 0` and `autosort_disabled = 1` in `pvr_init_params_t` (never use PVR-DMA/CH0 alongside GD-ROM).
   - Always pass `-N` to `mkdcdisc` so GDEmu CDIs stay compact (not padded to 700 MB).
6. **Host-test first:** Add host tests for every new codec/DSP/math kernel in `tests/host_test.c` and pass `python3 tools/build.py`.
7. **Follow the modular codec contract:** Add new video codecs under `src/codecs/video/dcv_vcodec_<name>.c` (audio under `src/codecs/audio/dcv_acodec_<name>.c`), gate them with `DCV_ENABLE_VCODEC_<NAME>` / `DCV_ENABLE_ACODEC_<NAME>`, and register them in `src/codecs/dcv_codec.c`.

---

## License

MIT License. See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
