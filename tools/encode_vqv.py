#!/usr/bin/env python3
"""Fast NumPy PowerVR2 VQ Video (.vqv) Encoder for AVCast (VQV1 & VQV2 Tiled).

VQV1: Single square PowerVR2 VQ texture (256/512/1024) with 256-entry RGB565 codebook.
VQV2 (--tiled): Grid of 256x256 PowerVR2 VQ tiles (e.g. 3x2 for 640x360 = 1,536
                unique 2x2 RGB565 blocks/frame, 6x richer color, 2.4x less VRAM!).
"""

import argparse
import struct
import subprocess
from pathlib import Path

import numpy as np


def refuse_c(path: Path) -> None:
    if str(path.resolve()).upper().startswith("C:"):
        raise SystemExit(f"Refusing to write to C: drive: {path}")


def build_morton_lut(grid_dim: int, bw: int, bh: int) -> np.ndarray:
    """Return 1D Morton-twiddled index for each (by, bx) in active region [0..bh) x [0..bw)."""
    xs = np.arange(bw, dtype=np.uint32)
    ys = np.arange(bh, dtype=np.uint32)
    bits = int(np.log2(grid_dim))
    mx = np.zeros(bw, dtype=np.uint32)
    my = np.zeros(bh, dtype=np.uint32)
    for b in range(bits):
        mx |= ((xs >> b) & 1) << (2 * b + 1)
        my |= ((ys >> b) & 1) << (2 * b)
    return (my[:, None] | mx[None, :]).reshape(-1)


def rgb_to_rgb565_le(blocks_f32: np.ndarray) -> bytes:
    """Pack (256, 4, 3) float32 RGB [0..255] into 2048-byte PowerVR2 VQ codebook."""
    u = np.clip(np.rint(blocks_f32), 0, 255).astype(np.uint16)
    r = (u[..., 0] >> 3) & 0x1F
    g = (u[..., 1] >> 2) & 0x3F
    b = (u[..., 2] >> 3) & 0x1F
    px = (r << 11) | (g << 5) | b
    return px.astype("<u2").tobytes()


def kmeans_vq_256(vecs: np.ndarray, prev_cb: np.ndarray | None,
                  iters: int = 4, sample_n: int = 4096) -> tuple[np.ndarray, np.ndarray]:
    """Fast vectorized 256-entry L2 k-means on (N, 12) float32 2x2 RGB blocks."""
    n = vecs.shape[0]
    rng = np.random.default_rng(1337)
    if n > sample_n:
        sub = vecs[rng.choice(n, size=sample_n, replace=False)]
    else:
        sub = vecs

    if prev_cb is not None:
        cb = prev_cb.copy()
    else:
        idx0 = np.linspace(0, n - 1, 256, dtype=np.int32)
        cb = vecs[idx0].copy()

    sub_n2 = np.sum(sub * sub, axis=1, keepdims=True)
    for _ in range(iters):
        cb_n2 = np.sum(cb * cb, axis=1)[None, :]
        dist = sub_n2 + cb_n2 - 2.0 * (sub @ cb.T)
        labels = np.argmin(dist, axis=1)
        counts = np.bincount(labels, minlength=256)
        non_empty = counts > 0
        sums = np.zeros_like(cb)
        np.add.at(sums, labels, sub)
        cb[non_empty] = sums[non_empty] / counts[non_empty, None]

    out_idx = np.empty(n, dtype=np.uint8)
    cb_n2 = np.sum(cb * cb, axis=1)[None, :]
    cb_t = cb.T
    chunk = 16384
    for s in range(0, n, chunk):
        e = min(s + chunk, n)
        x = vecs[s:e]
        out_idx[s:e] = np.argmin(cb_n2 - 2.0 * (x @ cb_t), axis=1).astype(np.uint8)
    return cb, out_idx


def quantize_with_cb(vecs: np.ndarray, cb: np.ndarray) -> np.ndarray:
    cb_n2 = np.sum(cb * cb, axis=1)[None, :]
    cb_t = cb.T
    n = vecs.shape[0]
    out_idx = np.empty(n, dtype=np.uint8)
    for s in range(0, n, 16384):
        e = min(s + 16384, n)
        out_idx[s:e] = np.argmin(cb_n2 - 2.0 * (vecs[s:e] @ cb_t), axis=1).astype(np.uint8)
    return out_idx


def encode_delta_runs(cur: np.ndarray, prev: np.ndarray) -> bytes:
    """Encode changed bytes between cur and prev as (skip_u16, run_u16, bytes[run])."""
    diff = np.flatnonzero(cur != prev)
    if diff.size == 0:
        return b""
    gaps = np.diff(diff)
    splits = np.flatnonzero(gaps > 4) + 1
    starts = np.concatenate(([diff[0]], diff[splits]))
    ends = np.concatenate((diff[splits - 1] + 1, [diff[-1] + 1]))

    out = bytearray()
    pos = 0
    raw = cur.tobytes()
    for s, e in zip(starts.tolist(), ends.tolist()):
        skip = s - pos
        while skip > 65535:
            out += struct.pack("<HH", 65535, 0)
            skip -= 65535
        run = e - s
        while run > 65535:
            out += struct.pack("<HH", skip, 65535)
            out += raw[s:s + 65535]
            s += 65535
            run -= 65535
            skip = 0
        out += struct.pack("<HH", skip, run)
        out += raw[s:e]
        pos = e
    return bytes(out)


def extract_2x2_blocks(img_rgb: np.ndarray) -> np.ndarray:
    """Extract PowerVR2 twiddled [TL, BL, TR, BR] 2x2 RGB blocks as (N, 12) float32."""
    tl = img_rgb[0::2, 0::2]
    bl = img_rgb[1::2, 0::2]
    tr = img_rgb[0::2, 1::2]
    br = img_rgb[1::2, 1::2]
    return np.stack([tl, bl, tr, br], axis=2).reshape(-1, 12).astype(np.float32)


def main() -> None:
    ap = argparse.ArgumentParser(description="Encode video to native Dreamcast .vqv (PowerVR2 VQ)")
    ap.add_argument("input", type=Path)
    ap.add_argument("output", type=Path)
    ap.add_argument("--wav", type=Path, default=None, help="Optional 44.1 kHz stereo WAV output")
    ap.add_argument("--width", type=int, default=640)
    ap.add_argument("--height", type=int, default=360)
    ap.add_argument("--fps", type=int, default=24)
    ap.add_argument("--duration", type=float, default=0.0, help="Optional max seconds")
    ap.add_argument("--keyint", type=int, default=48, help="Keyframe interval")
    ap.add_argument("--cb-refresh", type=int, default=6, help="Refresh codebook every N frames")
    ap.add_argument("--tiled", action="store_true",
                    help="Encode VQV2 multi-codebook 256x256 tiles (6x richer color, 2.4x less VRAM)")
    args = ap.parse_args()

    refuse_c(args.output)
    if args.wav:
        refuse_c(args.wav)

    w, h = args.width, args.height
    if (w & 1) or (h & 1):
        raise SystemExit("Width and height must be even for 2x2 VQ blocks.")

    if args.tiled:
        tex_dim = 256
        tiles_x = (w + tex_dim - 1) // tex_dim
        tiles_y = (h + tex_dim - 1) // tex_dim
        tile_count = tiles_x * tiles_y
        if tile_count > 8:
            raise SystemExit(f"Too many tiles ({tiles_x}x{tiles_y}={tile_count} > 8)")
    else:
        max_dim = max(w, h)
        tex_dim = 256 if max_dim <= 256 else (512 if max_dim <= 512 else 1024)
        tiles_x = 1
        tiles_y = 1
        tile_count = 1

    grid_dim = tex_dim // 2
    tile_idx_bytes = grid_dim * grid_dim

    # Precompute active rect and Morton LUT per tile
    tile_info = []
    for ty in range(tiles_y):
        py0 = ty * tex_dim
        py1 = min(py0 + tex_dim, h)
        for tx in range(tiles_x):
            px0 = tx * tex_dim
            px1 = min(px0 + tex_dim, w)
            bw = (px1 - px0) // 2
            bh = (py1 - py0) // 2
            tile_info.append((px0, py0, px1, py1, build_morton_lut(grid_dim, bw, bh)))

    if args.wav:
        wcmd = ["ffmpeg", "-y", "-v", "warning", "-i", str(args.input)]
        if args.duration > 0:
            wcmd += ["-t", f"{args.duration}"]
        wcmd += ["-vn", "-c:a", "pcm_s16le", "-ar", "44100", "-ac", "2", str(args.wav)]
        subprocess.run(wcmd, check=True)

    fcmd = ["ffmpeg", "-v", "error", "-i", str(args.input)]
    if args.duration > 0:
        fcmd += ["-t", f"{args.duration}"]
    fcmd += [
        "-vf", f"scale={w}:{h}:flags=lanczos,setsar=1",
        "-r", str(args.fps),
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-"
    ]
    proc = subprocess.Popen(fcmd, stdout=subprocess.PIPE)
    frame_rgb_bytes = w * h * 3

    args.output.parent.mkdir(parents=True, exist_ok=True)
    frame_idx = 0
    prev_grids = [np.zeros(tile_idx_bytes, dtype=np.uint8) for _ in range(tile_count)]
    prev_cbs: list[np.ndarray | None] = [None] * tile_count
    total_payload = 0

    with args.output.open("wb") as f:
        f.write(b"\x00" * 32)
        while True:
            raw = proc.stdout.read(frame_rgb_bytes)
            if len(raw) < frame_rgb_bytes:
                break
            img = np.frombuffer(raw, dtype=np.uint8).reshape(h, w, 3)

            is_key = (frame_idx == 0) or (frame_idx % args.keyint == 0)
            refresh_cb = is_key or (prev_cbs[0] is None) or (frame_idx % args.cb_refresh == 0)
            cb_mask = ((1 << tile_count) - 1) if refresh_cb else 0

            if not args.tiled:
                px0, py0, px1, py1, morton = tile_info[0]
                blocks = extract_2x2_blocks(img[py0:py1, px0:px1])
                if refresh_cb:
                    cb, active_idx = kmeans_vq_256(blocks, None if is_key else prev_cbs[0],
                                                   iters=5 if is_key else 2, sample_n=8192)
                    prev_cbs[0] = cb
                    cb_bytes = rgb_to_rgb565_le(cb.reshape(256, 4, 3))
                else:
                    active_idx = quantize_with_cb(blocks, prev_cbs[0])
                    cb_bytes = b""
                cur_grid = np.zeros(tile_idx_bytes, dtype=np.uint8)
                cur_grid[morton] = active_idx
                if is_key:
                    body, ftype = cur_grid.tobytes(), 0
                else:
                    delta = encode_delta_runs(cur_grid, prev_grids[0])
                    body, ftype = (delta, 1) if len(delta) < tile_idx_bytes else (cur_grid.tobytes(), 0)
                payload = cb_bytes + body
                prev_grids[0] = cur_grid
                f.write(struct.pack("<IBBH", len(payload), ftype, 1 if refresh_cb else 0, 0))
                f.write(payload)
                total_payload += len(payload) + 8
            else:
                # VQV2 tiled multi-codebook frame
                ftype = 0 if is_key else 1
                pkt = bytearray()
                for t in range(tile_count):
                    px0, py0, px1, py1, morton = tile_info[t]
                    blocks = extract_2x2_blocks(img[py0:py1, px0:px1])
                    if refresh_cb:
                        cb, active_idx = kmeans_vq_256(blocks, None if is_key else prev_cbs[t],
                                                       iters=4 if is_key else 2, sample_n=4096)
                        prev_cbs[t] = cb
                        pkt += rgb_to_rgb565_le(cb.reshape(256, 4, 3))
                    else:
                        active_idx = quantize_with_cb(blocks, prev_cbs[t])
                    cur_grid = np.zeros(tile_idx_bytes, dtype=np.uint8)
                    cur_grid[morton] = active_idx
                    if ftype == 0:
                        pkt += cur_grid.tobytes()
                    else:
                        delta = encode_delta_runs(cur_grid, prev_grids[t])
                        pkt += struct.pack("<I", len(delta))
                        pkt += delta
                    prev_grids[t] = cur_grid
                f.write(struct.pack("<IBBH", len(pkt), ftype, cb_mask, 0))
                f.write(pkt)
                total_payload += len(pkt) + 8

            frame_idx += 1
            if frame_idx % 120 == 0:
                print(f"  vqv: {frame_idx} frames ({total_payload / (1024*1024):.1f} MB)...", flush=True)

        proc.wait()
        f.seek(0)
        if args.tiled:
            f.write(struct.pack("<4sHHHHHHIIHHI",
                                b"VQV2", w, h, tex_dim, args.fps, 1, 0,
                                frame_idx, tile_idx_bytes, tiles_x, tiles_y, 0))
        else:
            f.write(struct.pack("<4sHHHHHHII2I",
                                b"VQV1", w, h, tex_dim, args.fps, 1, 0,
                                frame_idx, tile_idx_bytes, 0, 0))

    mb = args.output.stat().st_size / (1024 * 1024)
    kbps = (args.output.stat().st_size * 8 / max(1, frame_idx) * args.fps) / 1000.0
    mode = f"VQV2 {tiles_x}x{tiles_y}x{tex_dim}" if args.tiled else f"VQV1 {tex_dim}"
    print(f"Wrote {args.output} ({frame_idx} frames, {w}x{h} {mode}, {mb:.2f} MB, {kbps:.0f} kbps)")


if __name__ == "__main__":
    main()
