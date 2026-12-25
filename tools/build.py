#!/usr/bin/env python3
"""Config-driven build & verification script for AVCast.

Steps:
  A. Forbidden-call gate (no sq_cpy / memcpy / memmove / memset / pvr_prim / <math.h>)
  B. Host test (gcc -O2 -Wall -Wextra -Werror): IDCT, kosmaths, Audio Lab DSP, MPEG-2
  C. Dreamcast ELF (kos-cc -O3 -m4-single)
  D. Unpadded GDEmu CDI (mkdcdisc -N) when VIDEO_ASSETS_DIR has .m2v/.wav assets
"""

import os
import re
import shutil
import subprocess
from pathlib import Path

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


def step_host_test(cfg: dict) -> None:
    refuse_c(BUILD_DIR)
    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    bash = Path(cfg["MSYS2_BASH"])
    shz = to_msys(Path(cfg["SH4ZAM_DIR"]))
    ksma = to_msys(Path(cfg["KOSMATHS_DIR"]))
    hacc = to_msys(Path(cfg["HACC_DIR"]))
    alab = to_msys(Path(cfg["AUDIO_LAB_DIR"]))
    out_exe = BUILD_DIR / "dcv_host_test.exe"

    args = ""
    assets = Path(cfg.get("VIDEO_ASSETS_DIR", ""))
    ref_yuv = Path(cfg.get("REF_YUV_PATH", ""))
    m2v = assets / "DBZ_LP.M2V"
    if not m2v.is_file():
        m2v = assets / "dbz_somewhere_i_belong.m2v"
    if m2v.is_file():
        args += f' "{to_msys(m2v)}"'
        if ref_yuv.is_file():
            args += f' "{to_msys(ref_yuv)}"'

    run_msys_script(bash, "dcv_host_test", [
        f'cd "{to_msys(ROOT)}"',
        f'gcc -O2 -Wall -Wextra -Werror '
        f'-I include -I src/mpeg2 '
        f'-I "{shz}/include" '
        f'-I "{ksma}/include" '
        f'-I "{hacc}/include" '
        f'-I "{alab}/src/effects" '
        f'tests/host_test.c '
        f'src/mpeg2/sh4der_mpeg2_dec.c '
        f'src/mpeg2/sh4der_mpeg2_ring.c '
        f'src/audio/dcv_audio.c '
        f'"{shz}/source/sw/shz_xmtrx_sw.c" '
        f'-lm -o "{to_msys(out_exe)}"',
        f'"{to_msys(out_exe)}"{args}',
    ])


def step_dc_elf(cfg: dict) -> None:
    refuse_c(BUILD_DIR)
    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    bash = Path(cfg["MSYS2_BASH"])
    kos = to_msys(Path(cfg["KOS_BASE"]))
    shz = to_msys(Path(cfg["SH4ZAM_DIR"]))
    pvr = to_msys(Path(cfg["SH4DER_PVR_DIR"]))
    ksma = to_msys(Path(cfg["KOSMATHS_DIR"]))
    hacc = to_msys(Path(cfg["HACC_DIR"]))
    alab = to_msys(Path(cfg["AUDIO_LAB_DIR"]))
    elf = BUILD_DIR / "avcast_player.elf"

    run_msys_script(bash, "dcv_dc_elf", [
        f'cd "{to_msys(ROOT)}"',
        f'export KOS_BASE="{kos}"',
        '. "$KOS_BASE/environ.sh" >/dev/null',
        "export LC_ALL=C",
        'case " $KOS_CFLAGS " in *" -m4-single-only "*) echo "ERROR: -m4-single-only"; exit 1;; esac',
        'case " $KOS_CFLAGS " in *" -m4-single "*) ;; *) echo "ERROR: missing -m4-single"; exit 1;; esac',
        'export KOS_LDFLAGS="-Wl,--gc-sections $KOS_LD_SCRIPT -nostdlib $KOS_LIB_PATHS"',
        'export KOS_WRAPPERS_VERBOSE=1',
        'flags=(-O3 -ffast-math -ffp-contract=fast -fno-math-errno '
        '-freorder-blocks-algorithm=simple -fipa-pta -flto=auto -ffat-lto-objects)',
        f'objdir="{to_msys(BUILD_TMP)}"',
        f'includes=(-I include -I src/mpeg2 -I "{pvr}/include" -I "{ksma}/include" '
        f'-isystem "{shz}/include" -I "{hacc}/include" -I "{alab}/src/effects")',
        'objects=()',
        'for src in src/player/dcv_player.c src/mpeg2/sh4der_mpeg2_dec.c '
        'src/mpeg2/sh4der_mpeg2_ring.c '
        'src/mpeg2/sh4der_mpeg2_pvr.c src/audio/dcv_audio.c '
        f'"{pvr}/src/sh4der_pvrx.c" "{shz}/source/sh4/shz_mem_sh4.s" '
        f'"{shz}/source/sh4/shz_xmtrx_sh4.s"; do',
        '    obj="$objdir/${src##*/}.o"',
        '    kos-cc "${flags[@]}" -Wextra -std=gnu11 "${includes[@]}" -c "$src" -o "$obj"',
        '    objects+=("$obj")',
        'done',
        'kos-cc "${flags[@]}" "${objects[@]}" -lm -o '
        f'"{to_msys(elf)}"',
        'export PATH="/opt/toolchains/dc/sh-elf/bin:$PATH"',
        f'ls -la "{to_msys(elf)}"',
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
    for raw in playlist.read_text(encoding="utf-8").splitlines():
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
                copied += 1
    print(f"  Staged {copied} media files from {playlist}")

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
    print(f"  CDI: {cdi} ({sz} bytes, {mb:.2f} MB)")
    if sz >= 350 * 1024 * 1024:
        raise SystemExit(f"CDI unexpectedly large ({mb:.2f} MB >= 350 MB)")


def main() -> None:
    cfg = load_config(CFG_PATH)
    step_forbidden_check()
    step_host_test(cfg)
    step_dc_elf(cfg)
    step_build_cdi(cfg)
    print("\nSUMMARY: AVCast build and host verification completed cleanly.")
    print("NOTE: build/kos-player/avcast_player.cdi is NOT RUN until booted on hardware.")


if __name__ == "__main__":
    main()
