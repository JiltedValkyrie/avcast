#!/usr/bin/env python3
"""Fetch external dependencies for AVCast and generate config/config.local.

Usage:
  python3 tools/setup_deps.py                 # clone missing libs + write config.local
  python3 tools/setup_deps.py --build-ffmpeg  # also build minimal host + Dreamcast FFmpeg
  python3 tools/setup_deps.py --no-ffmpeg     # native MPEG-2 only (skip FFmpeg)
  python3 tools/setup_deps.py --check         # read-only status check (exit 0 if ready)
"""

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CFG_PATH = ROOT / "config" / "config.local"

REPOS = [
    ("SH4ZAM_DIR",     "sh4zam",     "https://github.com/gyrovorbis/sh4zam.git",        None),
    ("KOSMATHS_DIR",   "kosmaths",   "https://github.com/JiltedValkyrie/kosmaths.git",  None),
    ("SH4DER_PVR_DIR", "SH4DER-PVR", "https://github.com/JiltedValkyrie/SH4DER-PVR.git", None),
    ("HACC_DIR",       "HACC",       "https://github.com/JiltedValkyrie/HACC.git",      None),
    ("AUDIO_LAB_DIR",  "audio-lab",  "https://github.com/JiltedValkyrie/audio-lab.git", None),
]

FFMPEG_REPO = "https://github.com/FFmpeg/FFmpeg.git"
FFMPEG_BRANCH = "release/7.1"


def refuse_c_if_non_c_root(p: Path) -> None:
    if not str(ROOT.resolve()).upper().startswith("C:") and str(p.resolve()).upper().startswith("C:"):
        raise SystemExit(f"Refusing to write to C: drive: {p}")


def load_config(path: Path) -> dict:
    cfg = {}
    if not path.is_file():
        return cfg
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        val = v.strip()
        if val and not val.startswith("<"):
            cfg[k.strip()] = val
    return cfg


def clone_if_missing(dest: Path, url: str, branch: str = None) -> bool:
    if dest.is_dir():
        print(f"  [OK]    {dest}")
        return True
    refuse_c_if_non_c_root(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["git", "clone", "--depth", "1"]
    if branch:
        cmd += ["--branch", branch]
    cmd += [url, str(dest)]
    print(f"  [CLONE] {url} -> {dest}", flush=True)
    r = subprocess.run(cmd)
    return r.returncode == 0 and dest.is_dir()


def find_existing_repo(cfg: dict, key: str, deps_dir: Path, folder: str) -> Path:
    if key in cfg:
        p = Path(cfg[key])
        if p.is_dir():
            return p
    for cand in (deps_dir / folder, deps_dir / folder.lower(), deps_dir / folder.upper()):
        if cand.is_dir():
            return cand
    return deps_dir / folder


def detect_kos_base(cfg: dict, arg_val: str, deps_dir: Path) -> str:
    if arg_val:
        return str(Path(arg_val).resolve())
    if "KOS_BASE" in cfg:
        return cfg["KOS_BASE"]
    env_kos = os.environ.get("KOS_BASE", "").strip()
    if env_kos and Path(env_kos).is_dir():
        return env_kos
    cand = deps_dir / "KallistiOS"
    return str(cand) if cand.is_dir() else "<path-to-KallistiOS>"


def detect_mkdcdisc(cfg: dict, arg_val: str) -> str:
    if arg_val:
        return str(Path(arg_val).resolve())
    if "MKDCDISC" in cfg:
        return cfg["MKDCDISC"]
    found = shutil.which("mkdcdisc")
    return found if found else "<optional-path-to-mkdcdisc.exe>"


def detect_msys2_bash(cfg: dict, arg_val: str) -> str:
    if arg_val:
        return str(Path(arg_val).resolve())
    if "MSYS2_BASH" in cfg:
        return cfg["MSYS2_BASH"]
    default_win = Path(r"C:\msys64\usr\bin\bash.exe")
    if default_win.is_file():
        return str(default_win)
    found = shutil.which("bash")
    return found if found else "<path-to-msys2-bash.exe>"


def ffmpeg_ready(prefix: Path) -> bool:
    return (
        (prefix / "lib" / "libavformat.a").is_file()
        and (prefix / "lib" / "libavcodec.a").is_file()
        and (prefix / "lib" / "libavutil.a").is_file()
        and (prefix / "include" / "libavcodec" / "avcodec.h").is_file()
    )


def write_config(path: Path, values: dict) -> None:
    refuse_c_if_non_c_root(path)
    lines = [
        "# Generated/updated by tools/setup_deps.py (git-ignored).",
        "# One KEY=value per line, no quotes.",
        "",
    ]
    ordered = [
        "KOS_BASE",
        "SH4ZAM_DIR",
        "SH4DER_PVR_DIR",
        "KOSMATHS_DIR",
        "HACC_DIR",
        "AUDIO_LAB_DIR",
        "MKDCDISC",
        "MSYS2_BASH",
        "VIDEO_ASSETS_DIR",
        "REF_YUV_PATH",
        "FFMPEG_SRC_DIR",
        "FFMPEG_HOST_DIR",
        "FFMPEG_DC_DIR",
    ]
    for k in ordered:
        if k in values and values[k]:
            lines.append(f"{k}={values[k]}")
    for k, v in values.items():
        if k not in ordered and v:
            lines.append(f"{k}={v}")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def run_check(cfg: dict, with_ffmpeg: bool) -> int:
    print("== AVCast dependency check ==")
    missing = 0
    for key, _, _, _ in REPOS:
        val = cfg.get(key, "")
        ok = bool(val) and Path(val).is_dir()
        print(f"  [{'OK' if ok else 'MISS'}] {key}={val or '<unset>'}")
        if not ok:
            missing += 1

    kos = cfg.get("KOS_BASE", "")
    kos_ok = bool(kos) and (Path(kos) / "environ.sh").is_file()
    print(f"  [{'OK' if kos_ok else 'MISS'}] KOS_BASE={kos or '<unset>'}")
    if not kos_ok:
        missing += 1

    bash = cfg.get("MSYS2_BASH", "")
    bash_ok = bool(bash) and Path(bash).is_file()
    print(f"  [{'OK' if bash_ok else 'MISS'}] MSYS2_BASH={bash or '<unset>'}")
    if not bash_ok:
        missing += 1

    mk = cfg.get("MKDCDISC", "")
    mk_ok = bool(mk) and Path(mk).is_file()
    print(f"  [{'OK' if mk_ok else 'OPT '}] MKDCDISC={mk or '<unset>'}")

    if with_ffmpeg:
        for key in ("FFMPEG_HOST_DIR", "FFMPEG_DC_DIR"):
            val = cfg.get(key, "")
            ok = bool(val) and ffmpeg_ready(Path(val))
            print(f"  [{'OK' if ok else 'OPT '}] {key}={val or '<unset>'}")
    return 0 if missing == 0 else 1


def main() -> None:
    ap = argparse.ArgumentParser(description="Fetch AVCast dependencies and configure config/config.local.")
    ap.add_argument("--deps-dir", default=str(ROOT.parent), help="Directory for sibling library checkouts")
    ap.add_argument("--third-party-dir", default="", help="Directory for FFmpeg source/build (default: <deps-dir>/third_party)")
    ap.add_argument("--kos-base", default="", help="Path to KallistiOS checkout")
    ap.add_argument("--mkdcdisc", default="", help="Path to mkdcdisc executable")
    ap.add_argument("--msys2-bash", default="", help="Path to MSYS2 bash executable")
    ap.add_argument("--no-ffmpeg", action="store_true", help="Skip FFmpeg source clone and config")
    ap.add_argument("--build-ffmpeg", action="store_true", help="Run tools/build_ffmpeg.py after setup")
    ap.add_argument("--check", action="store_true", help="Read-only check of current config/config.local")
    args = ap.parse_args()

    cfg = load_config(CFG_PATH)
    with_ffmpeg = not args.no_ffmpeg

    if args.check:
        raise SystemExit(run_check(cfg, with_ffmpeg))

    deps_dir = Path(args.deps_dir).resolve()
    tp_dir = Path(args.third_party_dir).resolve() if args.third_party_dir else (deps_dir / "third_party")

    print("== Cloning missing AVCast library dependencies ==")
    values = dict(cfg)
    for key, folder, url, branch in REPOS:
        target = find_existing_repo(cfg, key, deps_dir, folder)
        if not clone_if_missing(target, url, branch):
            raise SystemExit(f"Failed to fetch {key} from {url}")
        values[key] = str(target)

    values["KOS_BASE"] = detect_kos_base(cfg, args.kos_base, deps_dir)
    values["MKDCDISC"] = detect_mkdcdisc(cfg, args.mkdcdisc)
    values["MSYS2_BASH"] = detect_msys2_bash(cfg, args.msys2_bash)

    if with_ffmpeg:
        ff_src = Path(cfg.get("FFMPEG_SRC_DIR", str(tp_dir / "ffmpeg-src")))
        ff_host = Path(cfg.get("FFMPEG_HOST_DIR", str(tp_dir / "ffmpeg-avcast" / "host")))
        ff_dc = Path(cfg.get("FFMPEG_DC_DIR", str(tp_dir / "ffmpeg-avcast" / "dc")))
        if not clone_if_missing(ff_src, FFMPEG_REPO, FFMPEG_BRANCH):
            raise SystemExit(f"Failed to fetch FFmpeg into {ff_src}")
        values["FFMPEG_SRC_DIR"] = str(ff_src)
        values["FFMPEG_HOST_DIR"] = str(ff_host)
        values["FFMPEG_DC_DIR"] = str(ff_dc)

    write_config(CFG_PATH, values)
    print(f"== Wrote {CFG_PATH} ==")

    if with_ffmpeg and args.build_ffmpeg:
        print("== Building minimal FFmpeg (host + Dreamcast) ==", flush=True)
        r = subprocess.run([sys.executable, str(ROOT / "tools" / "build_ffmpeg.py")])
        if r.returncode != 0:
            raise SystemExit(r.returncode)

    rc = run_check(values, with_ffmpeg)
    print("\nNext step: python3 tools/build.py")
    if with_ffmpeg and not args.build_ffmpeg:
        print("Optional (for .MP4 / MP2 audio): python3 tools/build_ffmpeg.py")
    raise SystemExit(rc)


if __name__ == "__main__":
    main()
