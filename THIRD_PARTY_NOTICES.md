# Third-Party Notices

`dc-videocodec` calls the following external libraries without copying their
source files into this repository:

- **KallistiOS (KOS)** — Dreamcast homebrew OS and hardware drivers.
  License: KallistiOS license (see its own `LICENSE`).
- **SH4ZAM** (Falco Girgis et al.) — SH-4 SIMD/XMTRX/FPU/memory math library.
  License: MIT.
- **KOSMOS Maths (`kosmaths`)** (Jilted Valkyrie) — SH-4 batched math, IDCT,
  2D block/MC, and store-queue helpers.
  Copyright (c) 2026 Jilted Valkyrie. See its own `LICENSE`.
- **SH4DER-PVR** (Jilted Valkyrie) — Dreamcast PVR2 helper layer (`sh4der_pvrx`,
  `sh4der_sqsend`).
  Copyright (c) 2026 Jilted Valkyrie. See its own `LICENSE`.
- **HACC** (Jilted Valkyrie) — Holly/PVR2 multi-pass ALU and YUV422 shader
  helpers (`hacc/core/sq.h`, `hacc/math/blend_alu.h`, `hacc/math/yuv_signed.h`).
  License: MIT.
- **Audio Lab / Alcove Room Sound** (Jilted Valkyrie) — 3-mode spatial output
  (`al_binaural.h`: Stereo / Pro Logic II / Headphones Binaural) and Hilbert
  matrix surround encoder (`al_pl2.h`).
  License: MIT.
