#!/usr/bin/env python3
"""Config-driven build & verification script for AVCast.

Steps:
  A. Forbidden-call gate (no sq_cpy / memcpy / memmove / memset / pvr_prim / <math.h>)
  B. Host test (gcc -O2 -Wall -Wextra -Werror): IDCT, kosmaths, Audio Lab DSP, MPEG-2
  C. Dreamcast ELF (kos-cc -O3 -m4-single)
  D. Unpadded GDEmu CDI (mkdcdisc -N) when VIDEO_ASSETS_DIR has .m2v/.wav assets
"""

import argparse
import os
import re
import shlex
import shutil
import subprocess
from pathlib import Path

ALL_VCODECS = ("mpeg2", "mpeg1", "mp4", "vq")
ALL_ACODECS = ("wav", "mp2", "aac")


def parse_codec_set(raw: str, allowed: tuple) -> set:
    if not raw or raw.strip().lower() == "all":
        return set(allowed)
    if raw.strip().lower() == "none":
        return set()
    chosen = {x.strip().lower() for x in raw.split(",") if x.strip()}
    unknown = chosen - set(allowed)
    if unknown:
        raise SystemExit(f"Unknown codec(s): {sorted(unknown)}. Allowed: {list(allowed)}")
    return chosen


def codec_build_spec(vcodecs: set, acodecs: set, has_ffmpeg: bool) -> dict:
    en_mp4 = ("mp4" in vcodecs)
    en_mp2 = ("mp2" in acodecs) and has_ffmpeg
    en_aac = ("aac" in acodecs) and has_ffmpeg
    need_ff = en_mp2 or en_aac
    defines = [
        f"-DDCV_ENABLE_VCODEC_MPEG2={1 if 'mpeg2' in vcodecs else 0}",
        f"-DDCV_ENABLE_VCODEC_MPEG1={1 if 'mpeg1' in vcodecs else 0}",
        f"-DDCV_ENABLE_VCODEC_MP4={1 if en_mp4 else 0}",
        f"-DDCV_ENABLE_VCODEC_VQ={1 if 'vq' in vcodecs else 0}",
        f"-DDCV_ENABLE_ACODEC_WAV={1 if 'wav' in acodecs else 0}",
        f"-DDCV_ENABLE_ACODEC_MP2={1 if en_mp2 else 0}",
        f"-DDCV_ENABLE_ACODEC_AAC={1 if en_aac else 0}",
    ]
    srcs = ["src/codecs/dcv_codec.c", "src/audio/dcv_audio_clock.c"]
    dc_asm_srcs = ["src/mpeg2/sh4_mpeg2_asm.S"]
    if "mpeg2" in vcodecs:
        srcs.append("src/codecs/video/dcv_vcodec_mpeg2.c")
    if "mpeg1" in vcodecs:
        srcs.append("src/media/dcv_mpegps.c")
        srcs.append("src/codecs/video/dcv_vcodec_mpeg1.c")
    if en_mp4:
        srcs.extend([
            "src/media/dcv_mp4.c",
            "src/h264/dcv_h264_cavlc.c",
            "src/h264/dcv_h264_dsp.c",
            "src/h264/dcv_h264_dec.c",
            "src/codecs/video/dcv_vcodec_mp4.c",
        ])
        dc_asm_srcs.append("src/h264/sh4_h264_asm.S")
    if "vq" in vcodecs:
        srcs.append("src/codecs/video/dcv_vcodec_vq.c")
    if "wav" in acodecs:
        srcs.append("src/codecs/audio/dcv_acodec_wav.c")
    if en_mp2:
        srcs.append("src/codecs/audio/dcv_acodec_mp2.c")
    if en_aac:
        srcs.append("src/codecs/audio/dcv_acodec_aac.c")
    return {
        "defines": " ".join(defines),
        "srcs": " ".join(srcs),
        "dc_asm_srcs": " ".join(dc_asm_srcs),
        "need_ffmpeg": need_ff,
    }

ROOT = Path(__file__).resolve().parent.parent
CFG_PATH = ROOT / "config" / "config.local"
BUILD_DIR = ROOT / "build" / "kos-player"
BUILD_TMP = BUILD_DIR / "tmp"

FORBIDDEN_RE = re.compile(
    r"(?<![A-Za-z0-9_.>])(sq_cpy|memcpy|memmove|memset|pvr_prim)\s*\("
)
MATH_INC_RE = re.compile(r"^[ \t]*#[ \t]*include[ \t]*[<\"]math\.h[>\"]", re.MULTILINE)


def load_config(path: Path) -> dict:
    if not path.is_file():
        raise SystemExit(
            f"Missing {path}. Copy config/config.example.cfg to config/config.local "
            "and fill in your local checkout paths."
        )
    cfg = {}
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        cfg[k.strip()] = v.strip()
    return cfg


def to_msys(p: Path) -> str:
    s = p.resolve().as_posix()
    if len(s) >= 2 and s[1] == ":":
        return f"/{s[0].lower()}{s[2:]}"
    return s


def refuse_c(p: Path) -> None:
    if str(p.resolve()).upper().startswith("C:"):
        raise SystemExit(f"Refusing to write to C: drive: {p}")


def strip_c_comments(text: str) -> str:
    out = []
    i, n = 0, len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                i += 1
        elif ch == "/" and nxt == "*":
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            out.append("\n" * text.count("\n", i, end))
            i = end
        elif ch in "\"'":
            end = i + 1
            while end < n and text[end] != ch and text[end] != "\n":
                end += 2 if text[end] == "\\" else 1
            end = min(end + 1, n)
            out.append(ch + ch)
            i = end
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def step_forbidden_check() -> None:
    print("== Step A: Forbidden-call check across include/, src/, tests/ ==")
    hits = []
    for sub in ("include", "src", "tests"):
        for path in sorted((ROOT / sub).rglob("*")):
            if path.suffix not in (".c", ".h") or not path.is_file():
                continue
            cleaned = strip_c_comments(path.read_text(encoding="utf-8", errors="replace"))
            for m in FORBIDDEN_RE.finditer(cleaned):
                hits.append(f"{path.relative_to(ROOT)}: forbidden call '{m.group(1)}'")
            if MATH_INC_RE.search(cleaned):
                hits.append(f"{path.relative_to(ROOT)}: forbidden #include <math.h>")
    if hits:
        for h in hits:
            print("  ERROR:", h)
        raise SystemExit("Forbidden-call check FAILED.")
    print("  OK: zero sq_cpy / memcpy / memmove / memset / pvr_prim / <math.h> calls.")


def run_msys_script(bash_exe: Path, name: str, body_lines) -> None:
    refuse_c(BUILD_TMP)
    BUILD_TMP.mkdir(parents=True, exist_ok=True)
    script = BUILD_TMP / f"{name}.sh"
    header = [
        "#!/usr/bin/env bash",
        "set -e",
        'export PATH="/mingw64/bin:/usr/bin:$PATH"',
        "export LC_ALL=C",
        f'export TEMP="{to_msys(BUILD_TMP)}"',
        'export TMP="$TEMP"',
        'export TMPDIR="$TEMP"',
    ]
    script.write_text("\n".join(header + list(body_lines)) + "\n", encoding="utf-8", newline="\n")
    env = dict(os.environ)
    env["MSYSTEM"] = "MINGW64"
    env["CHERE_INVOKING"] = "1"
    print(f"== MSYS2 script: {name}.sh ==", flush=True)
    r = subprocess.run([str(bash_exe), to_msys(script)], env=env)
    if r.returncode != 0:
        raise SystemExit(f"{name}.sh failed with rc={r.returncode}")


def ensure_synth_fixtures(tmp_dir: Path, vcodecs: set) -> dict:
    """Generate tiny cached synthetic test clips when ffmpeg is available on PATH."""
    out = {}
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        return out
    refuse_c(tmp_dir)
    tmp_dir.mkdir(parents=True, exist_ok=True)

    m2v = tmp_dir / "synth_test.m2v"
    ref_yuv = tmp_dir / "synth_ref.yuv"
    if not m2v.is_file() or not ref_yuv.is_file():
        subprocess.run([
            ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
            "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=25:duration=2.6",
            "-c:v", "mpeg2video", "-pix_fmt", "yuv420p", "-bf", "2", "-g", "12",
            "-f", "mpeg2video", str(m2v),
        ], check=False)
        if m2v.is_file():
            subprocess.run([
                ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
                "-i", str(m2v), "-frames:v", "32", "-pix_fmt", "yuv420p",
                "-f", "rawvideo", str(ref_yuv),
            ], check=False)
    if m2v.is_file():
        out["m2v"] = m2v
    if ref_yuv.is_file():
        out["ref_yuv"] = ref_yuv

    if "mpeg1" in vcodecs:
        mpg = tmp_dir / "synth_test.mpg"
        if not mpg.is_file():
            subprocess.run([
                ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
                "-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=25:duration=1.0",
                "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=1.0",
                "-c:v", "mpeg1video", "-pix_fmt", "yuv420p", "-g", "12", "-b:v", "800k",
                "-c:a", "mp2", "-ac", "2", "-b:a", "128k",
                "-f", "mpeg", str(mpg),
            ], check=False)
        if mpg.is_file():
            out["mpg"] = mpg

    if "mp4" in vcodecs:
        mp4 = tmp_dir / "synth_test_bl.mp4"
        if not mp4.is_file():
            subprocess.run([
                ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
                "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=24:duration=1.0",
                "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=22050:duration=1.0",
                "-c:v", "libx264", "-profile:v", "baseline", "-tune", "fastdecode",
                "-bf", "0", "-pix_fmt", "yuv420p", "-preset", "ultrafast",
                "-c:a", "aac", "-ac", "2", "-ar", "22050", "-b:a", "64k",
                str(mp4),
            ], check=False)
        if mp4.is_file():
            out["mp4"] = mp4

    return out


def step_host_test(cfg: dict, vcodecs: set, acodecs: set) -> None:
    refuse_c(BUILD_DIR)
    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    bash = Path(cfg["MSYS2_BASH"])
    shz = to_msys(Path(cfg["SH4ZAM_DIR"]))
    ksma = to_msys(Path(cfg["KOSMATHS_DIR"]))
    hacc = to_msys(Path(cfg["HACC_DIR"]))
    alab = to_msys(Path(cfg["AUDIO_LAB_DIR"]))
    ff_host_cfg = cfg.get("FFMPEG_HOST_DIR", "").strip()
    has_ff = bool(ff_host_cfg) and Path(ff_host_cfg).is_dir()
    spec = codec_build_spec(vcodecs, acodecs, has_ff)
    ff_inc = ""
    ff_lib = ""
    if spec["need_ffmpeg"]:
        ff_m = to_msys(Path(ff_host_cfg))
        ff_inc = f'-DDCV_HAVE_FFMPEG=1 -I "{ff_m}/include" '
        ff_lib = f'-L"{ff_m}/lib" -lavcodec -lavutil -lbcrypt '
    out_exe = BUILD_DIR / "dcv_host_test.exe"

    synth = ensure_synth_fixtures(BUILD_TMP, vcodecs)
    env_lines = []
    args = ""
    if "m2v" in synth:
        env_lines.append(f'export DCV_TEST_M2V="${{DCV_TEST_M2V:-{to_msys(synth["m2v"])}}}"')
        args += f' "{to_msys(synth["m2v"])}"'
        if "ref_yuv" in synth:
            env_lines.append(f'export DCV_REF_YUV="${{DCV_REF_YUV:-{to_msys(synth["ref_yuv"])}}}"')
            args += f' "{to_msys(synth["ref_yuv"])}"'
    if "mpg" in synth:
        env_lines.append(f'export DCV_TEST_MPG="${{DCV_TEST_MPG:-{to_msys(synth["mpg"])}}}"')
    if "mp4" in synth:
        env_lines.append(f'export DCV_TEST_MP4="${{DCV_TEST_MP4:-{to_msys(synth["mp4"])}}}"')

    run_msys_script(bash, "dcv_host_test", [
        f'cd "{to_msys(ROOT)}"',
        *env_lines,
        f'gcc -O2 -Wall -Wextra -Werror '
        f'{spec["defines"]} '
        f'{ff_inc}'
        f'-I include -I src/mpeg2 '
        f'-I "{shz}/include" '
        f'-I "{ksma}/include" '
        f'-I "{hacc}/include" '
        f'-I "{alab}/src/effects" '
        f'tests/host_test.c tests/mp4_input_test.c tests/audio_clock_test.c '
        f'src/mpeg2/sh4der_mpeg2_dec.c '
        f'src/mpeg2/sh4der_mpeg2_ring.c '
        f'{spec["srcs"]} '
        f'src/player/dcv_hud.c '
        f'src/player/dcv_vmu.c '
        f'src/player/dcv_vmu_lcd.c '
        f'src/audio/dcv_audio.c '
        f'"{shz}/source/sw/shz_xmtrx_sw.c" '
        f'{ff_lib}-lm -o "{to_msys(out_exe)}"',
        f'"{to_msys(out_exe)}"{args}',
    ])


def sh4zam_dc_flags(cfg: dict) -> tuple[str, str]:
    """Use the installed KOS port or a matched external header/archive pair."""
    archive = cfg.get("SH4ZAM_LIB", "").strip()
    if not archive:
        return "", "-lsh4zam"
    checkout = cfg.get("SH4ZAM_DIR", "").strip()
    if not checkout or not Path(archive).is_file() or not (Path(checkout) / "include").is_dir():
        raise SystemExit("SH4ZAM_LIB requires an existing archive and matching SH4ZAM_DIR headers")
    include = shlex.quote(to_msys(Path(checkout) / "include"))
    library = shlex.quote(to_msys(Path(archive)))
    return "-isystem " + include, library


def step_dc_elf(cfg: dict, vcodecs: set, acodecs: set) -> None:
    refuse_c(BUILD_DIR)
    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    bash = Path(cfg["MSYS2_BASH"])
    kos = to_msys(Path(cfg["KOS_BASE"]))
    shz_include, shz_library = sh4zam_dc_flags(cfg)
    pvr = to_msys(Path(cfg["SH4DER_PVR_DIR"]))
    ksma = to_msys(Path(cfg["KOSMATHS_DIR"]))
    hacc = to_msys(Path(cfg["HACC_DIR"]))
    alab = to_msys(Path(cfg["AUDIO_LAB_DIR"]))
    ff_dc_cfg = cfg.get("FFMPEG_DC_DIR", "").strip()
    has_ff = bool(ff_dc_cfg) and Path(ff_dc_cfg).is_dir()
    spec = codec_build_spec(vcodecs, acodecs, has_ff)
    ff_inc_args = ""
    ff_lib = ""
    if spec["need_ffmpeg"]:
        ff_m = to_msys(Path(ff_dc_cfg))
        ff_inc_args = f'-DDCV_HAVE_FFMPEG=1 -I "{ff_m}/include" '
        ff_lib = f'-L"{ff_m}/lib" -lavcodec -lavutil '
    elf = BUILD_DIR / "avcast_player.elf"
    print(f"== Step C: Building Dreamcast ELF (vcodecs={sorted(vcodecs)} acodecs={sorted(acodecs)} ffmpeg={spec['need_ffmpeg']}) ==", flush=True)

    run_msys_script(bash, "dcv_dc_elf", [
        f'cd "{to_msys(ROOT)}"',
        f'export KOS_BASE="{kos}"',
        '. "$KOS_BASE/environ.sh" >/dev/null',
        "export LC_ALL=C",
        'case " $KOS_CFLAGS " in *" -m4-single-only "*) echo "ERROR: -m4-single-only detected. Rebuild KOS with -m4-single under MSYSTEM=MINGW64."; exit 1;; esac',
        'case " $KOS_CFLAGS " in *" -m4-single "*) ;; *) echo "ERROR: missing -m4-single in KOS_CFLAGS."; exit 1;; esac',
        'export KOS_LDFLAGS="-Wl,--gc-sections $KOS_LD_SCRIPT -nostdlib $KOS_LIB_PATHS"',
        'ld_cnt=$(printf "%s" "$KOS_LDFLAGS" | grep -o "shlelf\\.xc" | wc -l)',
        'if [ "$ld_cnt" -gt 1 ]; then echo "ERROR: duplicate shlelf.xc in KOS_LDFLAGS"; exit 1; fi',
        'export KOS_WRAPPERS_VERBOSE=1',
        'flags=(-O3 -ffast-math -ffp-contract=fast -fno-math-errno '
        '-freorder-blocks-algorithm=simple -fipa-pta -flto=auto -ffat-lto-objects)',
        f'objdir="{to_msys(BUILD_TMP)}"',
        f'includes=({spec["defines"]} {ff_inc_args}-I include -I src/mpeg2 -I "{pvr}/include" -I "{ksma}/include" '
        f'{shz_include} -I "{hacc}/include" -I "{alab}/src/effects")',
        'objects=()',
        'for src in src/player/dcv_player.c src/player/dcv_hud.c src/player/dcv_vmu.c src/player/dcv_vmu_lcd.c '
        'src/mpeg2/sh4der_mpeg2_dec.c src/mpeg2/sh4der_mpeg2_ring.c '
        f'src/mpeg2/sh4der_mpeg2_pvr.c {spec["srcs"]} {spec["dc_asm_srcs"]} '
        'src/audio/dcv_audio.c '
        f'"{pvr}/src/sh4der_pvrx.c"; do',
        '    obj="$objdir/${src##*/}.o"',
        '    kos-cc "${flags[@]}" -Wextra -std=gnu11 "${includes[@]}" -c "$src" -o "$obj"',
        '    objects+=("$obj")',
        'done',
        'kos-cc "${flags[@]}" "${objects[@]}" '
        f'{shz_library} {ff_lib}-lm -o "{to_msys(elf)}"',
        'export PATH="/opt/toolchains/dc/sh-elf/bin:$PATH"',
        f'ls -la "{to_msys(elf)}"',
        f'sh-elf-size "{to_msys(elf)}"',
        f'static_bytes=$(sh-elf-size -B "{to_msys(elf)}" | awk "NR==2 {{print \\$4}}")',
        'echo "  ELF static RAM (text+data+bss): $static_bytes bytes"',
        'if [ "$static_bytes" -gt 10485760 ]; then echo "ERROR: ELF exceeds 10 MB Dreamcast RAM safety limit"; exit 1; fi',
        'if [ "$static_bytes" -gt 4194304 ]; then echo "WARNING: ELF exceeds 4 MB static RAM footprint"; fi',
        f'sh-elf-readelf -h "{to_msys(elf)}" | grep -E "Class:|Data:|Machine:"',
    ])


def step_build_cdi(cfg: dict) -> None:
    mkdcdisc = Path(cfg.get("MKDCDISC", ""))
    assets = Path(cfg.get("VIDEO_ASSETS_DIR", ""))
    playlist = assets / "PLAYLIST.TXT"

    if not mkdcdisc.is_file() or not playlist.is_file():
        print("== Step D: SKIP CDI (mkdcdisc or PLAYLIST.TXT not configured) ==")
        return

    print("== Step D: Building unpadded GDEmu CDI image (all playlist videos) ==", flush=True)
    stage = BUILD_DIR / "disc_stage"
    videos_stage = stage / "VIDEOS"
    refuse_c(stage)
    if stage.exists():
        shutil.rmtree(stage)
    videos_stage.mkdir(parents=True, exist_ok=True)

    shutil.copy2(playlist, videos_stage / "PLAYLIST.TXT")
    copied = 0
    staged_bytes = 0
    for raw in playlist.read_text(encoding="utf-8-sig").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split("|")
        for idx in (1, 2):
            if idx < len(parts) and parts[idx]:
                src = assets / parts[idx]
                if not src.is_file():
                    raise SystemExit(f"Missing playlist asset: {src}")
                shutil.copy2(src, videos_stage / parts[idx])
                staged_bytes += src.stat().st_size
                copied += 1
    print(f"  Staged {copied} media files ({staged_bytes / (1024.0 * 1024.0):.2f} MB) from {playlist}")

    elf = BUILD_DIR / "avcast_player.elf"
    cdi = BUILD_DIR / "avcast_player.cdi"
    refuse_c(cdi)
    if cdi.exists():
        cdi.unlink()

    cmd = [
        str(mkdcdisc),
        "-e", str(elf),
        "-F", "cdi",
        "-N",
        "-D", str(stage),
        "-s", "AVCAST01",
        "-n", "AVCAST",
        "--no-banner",
        "--disable-color",
        "--temp-dir", str(BUILD_TMP),
        "-o", str(cdi),
    ]
    r = subprocess.run(cmd)
    if r.returncode != 0 or not cdi.is_file():
        raise SystemExit(f"mkdcdisc failed with rc={r.returncode}")

    sz = cdi.stat().st_size
    mb = sz / (1024.0 * 1024.0)
    max_expected = max(400 * 1024 * 1024, int(staged_bytes * 1.35) + 64 * 1024 * 1024)
    if max_expected > 900 * 1024 * 1024:
        max_expected = 900 * 1024 * 1024
    print(f"  CDI: {cdi} ({sz} bytes, {mb:.2f} MB)")
    if sz >= max_expected:
        raise SystemExit(f"CDI unexpectedly large ({mb:.2f} MB >= {max_expected / (1024.0 * 1024.0):.2f} MB)")


def main() -> None:
    ap = argparse.ArgumentParser(description="Build and verify AVCast.")
    ap.add_argument("--vcodecs", default="all", help="Comma-separated video codecs: mpeg2,mpeg1,mp4 or all")
    ap.add_argument("--acodecs", default="all", help="Comma-separated audio codecs: wav,mp2,aac or all")
    ap.add_argument("--no-cdi", action="store_true", help="Skip CDI packaging step")
    ap.add_argument("--no-host", action="store_true", help="Skip host test step")
    args = ap.parse_args()

    vcodecs = parse_codec_set(args.vcodecs, ALL_VCODECS)
    acodecs = parse_codec_set(args.acodecs, ALL_ACODECS)
    cfg = load_config(CFG_PATH)
    step_forbidden_check()
    if not args.no_host:
        step_host_test(cfg, vcodecs, acodecs)
    step_dc_elf(cfg, vcodecs, acodecs)
    if not args.no_cdi:
        step_build_cdi(cfg)
    print("\nSUMMARY: AVCast build and host verification completed cleanly.")


if __name__ == "__main__":
    main()
