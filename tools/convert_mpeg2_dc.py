#!/usr/bin/env python3
"""Convert a video file to Dreamcast-ready progressive MPEG-2 (.m2v) + PCM WAV (.wav).

Outputs (all under --out-dir, never C:):
  - <stem>.m2v      : progressive MPEG-2 elementary video stream (IBBPBBP... GOP)
  - <stem>.wav      : 22050 Hz 16-bit signed LE stereo PCM audio
  - playlist.txt    : pipe-delimited playlist manifest (appends or updates entry)
"""

import argparse
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_OUT_DIR = ROOT / "assets" / "videos"
REF_DIR = ROOT / "build" / "sh4der_mpeg2"


def refuse_c(p: Path) -> None:
    if str(p.resolve()).upper().startswith("C:"):
        raise SystemExit(f"Refusing to write to C: drive: {p}")


def probe_video(path: Path) -> dict:
    cmd = [
        "ffprobe", "-v", "error",
        "-show_format", "-show_streams",
        "-of", "json",
        str(path),
    ]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"ffprobe failed on {path}:\n{r.stderr}")
    return json.loads(r.stdout)


def convert(src: Path, out_dir: Path, stem: str, title: str,
            width: int, height: int, fps: int, bitrate: str,
            maxrate: str, bufsize: str, gop: int, bframes: int,
            sample_rate: int, make_ref_yuv: bool) -> None:
    refuse_c(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    m2v_path = out_dir / f"{stem}.m2v"
    wav_path = out_dir / f"{stem}.wav"
    playlist_path = out_dir / "playlist.txt"

    refuse_c(m2v_path)
    refuse_c(wav_path)
    refuse_c(playlist_path)

    print(f"== Probing source: {src} ==")
    info = probe_video(src)
    duration = float(info.get("format", {}).get("duration", 0.0))
    duration_sec = int(round(duration))
    print(f"   duration={duration:.2f}s ({duration_sec}s)")

    print(f"== Encoding MPEG-2 elementary stream -> {m2v_path} ==")
    vcmd = [
        "ffmpeg", "-y", "-i", str(src),
        "-an",
        "-c:v", "mpeg2video",
        "-pix_fmt", "yuv420p",
        "-s", f"{width}x{height}",
        "-r", str(fps),
        "-g", str(gop),
        "-bf", str(bframes),
        "-sc_threshold", "0",
        "-b:v", bitrate,
        "-maxrate", maxrate,
        "-bufsize", bufsize,
        "-flags", "-ildct-ilme",
        "-f", "mpeg2video",
        str(m2v_path),
    ]
    r = subprocess.run(vcmd)
    if r.returncode != 0:
        raise SystemExit(f"ffmpeg video encode failed with rc={r.returncode}")

    print(f"== Extracting PCM audio -> {wav_path} ==")
    acmd = [
        "ffmpeg", "-y", "-i", str(src),
        "-vn",
        "-acodec", "pcm_s16le",
        "-ar", str(sample_rate),
        "-ac", "2",
        str(wav_path),
    ]
    r = subprocess.run(acmd)
    if r.returncode != 0:
        raise SystemExit(f"ffmpeg audio encode failed with rc={r.returncode}")

    print(f"== Writing playlist manifest -> {playlist_path} ==")
    new_line = f"{title}|{m2v_path.name}|{wav_path.name}|{width}|{height}|{fps}|{duration_sec}"
    existing = []
    if playlist_path.is_file():
        for line in playlist_path.read_text(encoding="utf-8").splitlines():
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            parts = s.split("|")
            if len(parts) >= 2 and parts[1] == m2v_path.name:
                continue
            existing.append(s)
    existing.append(new_line)
    header = "# title|m2v_path|wav_path|width|height|fps|duration_sec\n"
    playlist_path.write_text(header + "\n".join(existing) + "\n", encoding="utf-8")

    print("== Verifying output .m2v with ffprobe ==")
    out_info = probe_video(m2v_path)
    vstream = out_info["streams"][0]
    print(
        f"   codec={vstream.get('codec_name')} "
        f"{vstream.get('width')}x{vstream.get('height')} "
        f"pix_fmt={vstream.get('pix_fmt')} "
        f"r_frame_rate={vstream.get('r_frame_rate')} "
        f"size={m2v_path.stat().st_size} bytes"
    )
    fcmd = [
        "ffprobe", "-v", "error",
        "-select_streams", "v:0",
        "-show_entries", "frame=pict_type",
        "-read_intervals", "%+#20",
        "-of", "csv=p=0",
        str(m2v_path),
    ]
    fr = subprocess.run(fcmd, capture_output=True, text=True)
    if fr.returncode == 0:
        types = [t.strip() for t in fr.stdout.splitlines() if t.strip()]
        print(f"   first {len(types)} frame types: {' '.join(types)}")

    if make_ref_yuv:
        refuse_c(REF_DIR)
        REF_DIR.mkdir(parents=True, exist_ok=True)
        ref_yuv = REF_DIR / "ref_first30.yuv"
        refuse_c(ref_yuv)
        print(f"== Extracting first 30 reference frames -> {ref_yuv} ==")
        rcmd = [
            "ffmpeg", "-y", "-i", str(m2v_path),
            "-frames:v", "30",
            "-f", "rawvideo",
            "-pix_fmt", "yuv420p",
            str(ref_yuv),
        ]
        rr = subprocess.run(rcmd)
        if rr.returncode != 0:
            raise SystemExit(f"ffmpeg ref_first30.yuv failed with rc={rr.returncode}")
        print(f"   ref_first30.yuv size={ref_yuv.stat().st_size} bytes")

    print("== DONE ==")


def main() -> None:
    ap = argparse.ArgumentParser(description="Convert video to Dreamcast MPEG-2 + WAV")
    ap.add_argument("src", type=Path)
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)
    ap.add_argument("--stem", default="dbz_somewhere_i_belong")
    ap.add_argument("--title", default="DBZ - Linkin Park: Somewhere I Belong")
    ap.add_argument("--width", type=int, default=320)
    ap.add_argument("--height", type=int, default=240)
    ap.add_argument("--fps", type=int, default=25)
    ap.add_argument("--bitrate", default="900k")
    ap.add_argument("--maxrate", default="1400k")
    ap.add_argument("--bufsize", default="600k")
    ap.add_argument("--gop", type=int, default=15)
    ap.add_argument("--bframes", type=int, default=2)
    ap.add_argument("--sample-rate", type=int, default=22050)
    ap.add_argument("--ref-yuv", action="store_true")
    args = ap.parse_args()

    convert(
        args.src, args.out_dir, args.stem, args.title,
        args.width, args.height, args.fps, args.bitrate,
        args.maxrate, args.bufsize, args.gop, args.bframes,
        args.sample_rate, args.ref_yuv,
    )


if __name__ == "__main__":
    main()
