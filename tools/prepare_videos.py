#!/usr/bin/env python3
"""One-line video ingest & playlist builder for AVCast (Dreamcast).

Drop videos into `videos_in/` (gitignored) or pass file paths on the CLI, and
this script automatically:
  1. Probes each input with ffprobe (resolution, DAR, fps, bitrate, duration).
  2. Caps resolution, fps, and bitrate to stay inside Dreamcast's 33.3 ms
     (30 fps) SH-4 + Holly frame budget (preserving true display aspect ratio).
  3. Encodes clean 8.3 ISO-9660 files into `assets/videos/` (originals untouched).
  4. Writes or appends `assets/videos/PLAYLIST.TXT` ready for `tools/build.py`.

Examples:
    # Convert everything dropped into videos_in/ using MPEG-2 (fastest, default)
    python3 tools/prepare_videos.py

    # Convert specific files and build a fresh playlist
    python3 tools/prepare_videos.py clip1.mp4 movie.mkv

    # Append a clip to an existing playlist using H.264 baseline fastdecode
    python3 tools/prepare_videos.py --codec mp4 --append intro.mp4

    # Preview target resolutions/bitrates without encoding
    python3 tools/prepare_videos.py --dry-run
"""

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_IN_DIR = ROOT / "videos_in"
DEFAULT_OUT_DIR = ROOT / "assets" / "videos"

VIDEO_EXTS = {
    ".mp4", ".mkv", ".mov", ".avi", ".webm",
    ".mpg", ".mpeg", ".m2v", ".m4v", ".ts", ".wmv", ".flv",
}

# Measured Dreamcast SH-4 + Holly 33.3 ms (30 fps) silicon budgets per codec.
# Each entry caps max width/height (for 16:9 vs 4:3), max fps, and max video
# bitrate (kbps) so VDEC + IO + PK+SQ + GPU stays inside the 33.3 ms cycle.
CODEC_BUDGETS = {
    "mpeg2": {
        "wide_w": 480, "wide_h": 272,
        "std_w":  384, "std_h":  288,
        "max_fps": 30,
        "max_v_kbps": 1800,
        "maxrate_kbps": 2500,
        "bufsize_bits": 1835008,
        "wav_hz": 22050,
    },
    "mpeg1": {
        "wide_w": 480, "wide_h": 272,
        "std_w":  384, "std_h":  288,
        "max_fps": 30,
        "max_v_kbps": 1500,
        "maxrate_kbps": 2000,
        "bufsize_bits": 327680,
        "a_kbps": 128,
        "a_hz": 44100,
    },
    "mp4": {
        "wide_w": 384, "wide_h": 224,
        "std_w":  320, "std_h":  240,
        "max_fps": 24,
        "max_v_kbps": 400,
        "maxrate_kbps": 520,
        "bufsize_kbps": 800,
        "a_kbps": 96,
        "a_hz": 44100,
    },
}


def refuse_c(path: Path) -> None:
    if str(path.resolve()).upper().startswith("C:"):
        raise SystemExit(f"Refusing to write to C: drive: {path}")


def parse_int(raw, fallback: int = 0) -> int:
    if raw is None or raw in ("", "N/A"):
        return fallback
    try:
        return int(float(raw))
    except (ValueError, TypeError):
        return fallback


def parse_float(raw, fallback: float = 0.0) -> float:
    if raw is None or raw in ("", "N/A"):
        return fallback
    try:
        return float(raw)
    except (ValueError, TypeError):
        return fallback


def parse_frac(raw: str, fallback: float) -> float:
    if not raw or raw in ("0/0", "N/A"):
        return fallback
    if "/" in raw:
        a, b = raw.split("/", 1)
        try:
            fa, fb = float(a), float(b)
            return (fa / fb) if fb > 0.0 else fallback
        except ValueError:
            return fallback
    try:
        v = float(raw)
        return v if v > 0.0 else fallback
    except ValueError:
        return fallback


def parse_dar(raw: str, w: int, h: int) -> float:
    if raw and ":" in raw and raw != "0:1":
        a, b = raw.split(":", 1)
        try:
            fa, fb = float(a), float(b)
            if fa > 0.0 and fb > 0.0:
                return fa / fb
        except ValueError:
            pass
    return (float(w) / float(h)) if (w > 0 and h > 0) else (4.0 / 3.0)


def probe_media(path: Path) -> dict:
    cmd = [
        "ffprobe", "-v", "error",
        "-show_entries", "format=duration,bit_rate:stream=codec_type,codec_name,width,height,display_aspect_ratio,r_frame_rate,avg_frame_rate,bit_rate",
        "-of", "json",
        str(path),
    ]
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode != 0:
        raise SystemExit(f"ffprobe failed on {path}:\n{r.stderr}")
    data = json.loads(r.stdout)
    vstream = None
    has_audio = False
    for st in data.get("streams", []):
        ct = st.get("codec_type")
        if ct == "video" and vstream is None:
            vstream = st
        elif ct == "audio":
            has_audio = True
    if not vstream:
        raise SystemExit(f"No video stream found in {path}")

    w = max(16, parse_int(vstream.get("width"), 320))
    h = max(16, parse_int(vstream.get("height"), 240))
    dar = parse_dar(vstream.get("display_aspect_ratio", ""), w, h)
    fps = parse_frac(vstream.get("avg_frame_rate", ""), 0.0)
    if fps <= 0.0 or fps > 120.0:
        fps = parse_frac(vstream.get("r_frame_rate", ""), 24.0)

    fmt = data.get("format", {})
    dur = max(0.0, parse_float(fmt.get("duration"), 0.0))
    v_bps = parse_int(vstream.get("bit_rate"), 0)
    if v_bps <= 0:
        f_bps = parse_int(fmt.get("bit_rate"), 0)
        v_bps = max(0, f_bps - (128000 if has_audio else 0))

    return {
        "width": w,
        "height": h,
        "dar": dar,
        "fps": fps,
        "duration": int(round(dur)),
        "v_kbps": v_bps // 1000,
        "has_audio": has_audio,
    }


def round16(v: float, lo: int = 16) -> int:
    n = int(round(v / 16.0)) * 16
    return max(lo, n)


def plan_target(info: dict, codec: str, max_fps_override: int) -> dict:
    b = CODEC_BUDGETS[codec]
    is_wide = info["dar"] >= 1.5
    cap_w = b["wide_w"] if is_wide else b["std_w"]
    cap_h = b["wide_h"] if is_wide else b["std_h"]

    # Fit inside (cap_w, cap_h) while preserving true display aspect ratio.
    src_w = min(info["width"], cap_w)
    dar = info["dar"]
    if src_w / dar <= cap_h:
        out_w = round16(src_w)
        out_h = round16(out_w / dar)
    else:
        out_h = round16(min(info["height"], cap_h))
        out_w = round16(out_h * dar)
    out_w = min(out_w, cap_w)
    out_h = min(out_h, cap_h)

    fps_cap = max_fps_override if max_fps_override > 0 else b["max_fps"]
    src_fps = info["fps"]
    if src_fps > fps_cap + 0.5:
        out_fps = fps_cap
    elif abs(src_fps - 23.976) < 0.15 or abs(src_fps - 24.0) < 0.15:
        out_fps = 24
    elif abs(src_fps - 25.0) < 0.15:
        out_fps = 25
    elif abs(src_fps - 29.97) < 0.15 or abs(src_fps - 30.0) < 0.15:
        out_fps = min(30, fps_cap)
    else:
        out_fps = max(12, min(int(round(src_fps)), fps_cap))

    # MPEG-1/2 only support standard frame rates (24, 25, 30 fps) cleanly.
    if codec in ("mpeg1", "mpeg2"):
        valid = [f for f in (24, 25, 30) if f <= max(24, fps_cap)]
        out_fps = min(valid, key=lambda f: abs(f - out_fps))

    # Clamp bitrate to the 33.3 ms budget if source is higher (or unknown).
    src_kbps = info["v_kbps"]
    if src_kbps <= 0 or src_kbps > b["max_v_kbps"]:
        v_kbps = b["max_v_kbps"]
    else:
        v_kbps = max(200, src_kbps)
    maxrate = max(v_kbps, min(b["maxrate_kbps"], int(v_kbps * 1.4)))

    return {
        "width": out_w,
        "height": out_h,
        "fps": out_fps,
        "v_kbps": v_kbps,
        "maxrate_kbps": maxrate,
        "duration": info["duration"],
        "has_audio": info["has_audio"],
    }


def make_iso_stem(path: Path, used: set) -> str:
    clean = re.sub(r"[^A-Za-z0-9]", "", path.stem).upper()
    base = (clean[:6] or "CLIP").ljust(2, "X")
    cand = base[:8]
    idx = 1
    while cand in used:
        suffix = f"_{idx}"
        cand = base[: max(1, 8 - len(suffix))] + suffix
        idx += 1
    used.add(cand)
    return cand


def clean_title(path: Path) -> str:
    title = path.stem.replace("_", " ").replace("|", "-").strip()
    title = re.sub(r"\s+", " ", title)
    return title[:60] or "Untitled"


def encode_one(src: Path, out_dir: Path, stem: str, codec: str, plan: dict, dry_run: bool) -> tuple:
    vf = f"scale={plan['width']}:{plan['height']},setsar=1"
    b = CODEC_BUDGETS[codec]

    if codec == "mpeg2":
        v_name = f"{stem}.M2V"
        a_name = f"{stem}.WAV" if plan["has_audio"] else ""
        v_out = out_dir / v_name
        a_out = out_dir / a_name if a_name else None
        cmd_v = [
            "ffmpeg", "-y", "-i", str(src),
            "-map", "0:v:0", "-an", "-sn",
            "-vf", vf, "-r", str(plan["fps"]),
            "-c:v", "mpeg2video",
            "-b:v", f"{plan['v_kbps']}k",
            "-maxrate", f"{plan['maxrate_kbps']}k",
            "-bufsize", str(b["bufsize_bits"]),
            "-g", "15", "-bf", "2",
            "-flags", "+cgop", "-sc_threshold", "1000000000",
            "-dc", "9", "-pix_fmt", "yuv420p",
            "-f", "mpeg2video", str(v_out),
        ]
        cmd_a = [
            "ffmpeg", "-y", "-i", str(src),
            "-map", "0:a:0", "-vn", "-sn",
            "-c:a", "pcm_s16le", "-ar", str(b["wav_hz"]), "-ac", "2",
            str(a_out),
        ] if a_out else None

        if not dry_run:
            subprocess.run(cmd_v, check=True)
            if cmd_a:
                subprocess.run(cmd_a, check=True)
        return v_name, a_name

    if codec == "mpeg1":
        v_name = f"{stem}.MPG"
        v_out = out_dir / v_name
        cmd = [
            "ffmpeg", "-y", "-i", str(src),
            "-map", "0:v:0", "-sn",
            "-vf", vf, "-r", str(plan["fps"]),
            "-c:v", "mpeg1video",
            "-b:v", f"{plan['v_kbps']}k",
            "-maxrate", f"{plan['maxrate_kbps']}k",
            "-bufsize", str(b["bufsize_bits"]),
            "-g", "15", "-bf", "2", "-pix_fmt", "yuv420p",
        ]
        if plan["has_audio"]:
            cmd += ["-map", "0:a:0?", "-c:a", "mp2", "-b:a", f"{b['a_kbps']}k", "-ar", str(b["a_hz"]), "-ac", "2"]
        else:
            cmd += ["-an"]
        cmd += ["-f", "mpeg", str(v_out)]
        if not dry_run:
            subprocess.run(cmd, check=True)
        return v_name, ""

    # mp4 (H.264 Constrained Baseline fastdecode + AAC-LC)
    v_name = f"{stem}.MP4"
    v_out = out_dir / v_name
    cmd = [
        "ffmpeg", "-y", "-i", str(src),
        "-map", "0:v:0", "-sn",
        "-vf", vf, "-r", str(plan["fps"]),
        "-c:v", "libx264", "-profile:v", "baseline", "-tune", "fastdecode",
        "-preset", "fast",
        "-b:v", f"{plan['v_kbps']}k",
        "-maxrate", f"{plan['maxrate_kbps']}k",
        "-bufsize", f"{b['bufsize_kbps']}k",
        "-g", str(plan["fps"] * 2), "-bf", "0", "-pix_fmt", "yuv420p",
    ]
    if plan["has_audio"]:
        cmd += ["-map", "0:a:0?", "-c:a", "aac", "-b:a", f"{b['a_kbps']}k", "-ar", str(b["a_hz"]), "-ac", "2"]
    else:
        cmd += ["-an"]
    cmd += ["-movflags", "+faststart", str(v_out)]
    if not dry_run:
        subprocess.run(cmd, check=True)
    return v_name, ""


def collect_inputs(raw_inputs: list) -> list:
    if not raw_inputs:
        if not DEFAULT_IN_DIR.is_dir():
            return []
        targets = [str(DEFAULT_IN_DIR)]
    else:
        targets = raw_inputs
    found = []
    for item in targets:
        p = Path(item)
        if p.is_dir():
            for child in sorted(p.iterdir()):
                if child.is_file() and child.suffix.lower() in VIDEO_EXTS:
                    found.append(child)
        elif p.is_file():
            found.append(p)
        else:
            raise SystemExit(f"Input not found: {item}")
    return found


def main() -> None:
    ap = argparse.ArgumentParser(
        description="Convert videos to fit Dreamcast's 33.3 ms frame budget and build PLAYLIST.TXT."
    )
    ap.add_argument(
        "inputs", nargs="*",
        help="Video files or folders (default: videos_in/).",
    )
    ap.add_argument(
        "--codec", choices=("mpeg2", "mpeg1", "mp4"), default="mpeg2",
        help="Target codec (default: mpeg2 for fastest 24-30 fps Dreamcast playback).",
    )
    ap.add_argument(
        "--fps", type=int, default=0,
        help="Optional max FPS cap (default: codec 33.3 ms budget cap).",
    )
    ap.add_argument(
        "--out-dir", type=Path, default=DEFAULT_OUT_DIR,
        help="Output directory for converted assets and PLAYLIST.TXT (default: assets/videos).",
    )
    ap.add_argument(
        "--append", action="store_true",
        help="Append to existing PLAYLIST.TXT instead of replacing it.",
    )
    ap.add_argument(
        "--dry-run", action="store_true",
        help="Show planned resolutions, FPS, bitrates, and playlist entries without encoding.",
    )
    args = ap.parse_args()

    files = collect_inputs(args.inputs)
    if not files:
        print(f"No video files found. Drop videos into {DEFAULT_IN_DIR} or pass file paths.")
        sys.exit(0)

    if not args.dry_run:
        refuse_c(args.out_dir)
        args.out_dir.mkdir(parents=True, exist_ok=True)
    playlist_path = args.out_dir / "PLAYLIST.TXT"

    existing_lines = []
    used_stems = set()
    if args.append and playlist_path.is_file():
        for ln in playlist_path.read_text(encoding="utf-8-sig").splitlines():
            s = ln.strip()
            if s and not s.startswith("#"):
                existing_lines.append(s)
                parts = s.split("|")
                if len(parts) >= 2:
                    used_stems.add(Path(parts[1]).stem.upper())

    new_lines = []
    for src in files:
        info = probe_media(src)
        plan = plan_target(info, args.codec, args.fps)
        stem = make_iso_stem(src, used_stems)
        title = clean_title(src)
        print(
            f"==> {src.name}: {info['width']}x{info['height']}@{info['fps']:.2f} "
            f"({info['v_kbps']}k) -> {plan['width']}x{plan['height']}@{plan['fps']} "
            f"({plan['v_kbps']}k {args.codec.upper()}) as {stem}",
            flush=True,
        )
        v_name, a_name = encode_one(src, args.out_dir, stem, args.codec, plan, args.dry_run)
        new_lines.append(
            f"{title}|{v_name}|{a_name}|{plan['width']}|{plan['height']}|{plan['fps']}|{plan['duration']}"
        )

    total_entries = len(existing_lines) + len(new_lines)
    if total_entries > 32:
        print(f"WARNING: {total_entries} entries exceeds Dreamcast player limit of 32.", file=sys.stderr)

    all_lines = ["# title|m2v_path|wav_path|width|height|fps|duration_sec"] + existing_lines + new_lines
    if args.dry_run:
        print("\n--- Dry-run PLAYLIST.TXT ---")
        print("\n".join(all_lines))
        return

    playlist_path.write_text("\n".join(all_lines) + "\n", encoding="utf-8", newline="\n")
    print(f"\nWrote {playlist_path} ({total_entries} entries).")
    print("Next step: python3 tools/build.py")


if __name__ == "__main__":
    main()
