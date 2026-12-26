# AVCast Agent Rules

- Never tell the user whether a build, binary, ELF, or CDI has or has not been run on hardware.
- Never write, print, or record "NOT RUN on hardware" (or similar hardware-execution disclaimers) in responses, build scripts, READMEs, or status notes.
- Zero forbidden calls (`sq_cpy`, `memcpy`, `memmove`, `memset`, `pvr_prim`, `<math.h>`) in `include/`, `src/`, or `tests/`. Use SH4ZAM (`shz_*`) and `kosmaths` (`ksma_*`).
- Always build Dreamcast targets with `MSYSTEM=MINGW64` and `-m4-single` (never `-m4-single-only`).
- Keep external builds/caches off `C:`.
- NO exceptions: every code completion MUST go through full subagent code review passes (SH4ZAM, kosmaths, perf, beauty, modularity, and docs) and resolve findings before committing.
