#!/usr/bin/env python3
"""Build minimal static FFmpeg (mov/h264/aac/mp2) for AVCast:
  - host/  : MinGW64 gcc (for tests/host_test.c)
  - dc/    : Dreamcast kos-cc matching KallistiOS -m4-single ABI

All builds and outputs stay on D: (never C:).
Reads optional paths from config/config.local; auto-clones FFmpeg release/7.1
(--depth 1) if FFMPEG_SRC_DIR is missing.

Important Dreamcast build-flag rules:
  - Run under MSYSTEM=MINGW64 with /mingw64/bin in PATH (otherwise KOS falls
    back to -m4-single-only).
  - Pass --cc=kos-cc with --extra-ldflags="". Do NOT pass $KOS_LDFLAGS because
    kos-cc already injects it; duplicating it causes ld to reject shlelf.xc.
"""

import argparse
import os
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CFG_PATH = ROOT / "config" / "config.local"
BUILD_TMP = ROOT / "build" / "ffmpeg-tmp"
FFMPEG_REPO = "https://github.com/FFmpeg/FFmpeg.git"
FFMPEG_BRANCH = "release/7.1"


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


def to_msys(p: Path) -> str:
    s = p.resolve().as_posix()
    if len(s) >= 2 and s[1] == ":":
        return f"/{s[0].lower()}{s[2:]}"
    return s


def refuse_c(p: Path) -> None:
    if str(p.resolve()).upper().startswith("C:"):
        raise SystemExit(f"Refusing to write to C: drive: {p}")


COMMON_FLAGS = [
    "--disable-everything",
    "--disable-programs",
    "--disable-doc",
    "--disable-network",
    "--disable-autodetect",
    "--disable-asm",
    "--disable-debug",
    "--disable-pthreads",
    "--disable-w32threads",
    "--disable-os2threads",
    "--disable-avdevice",
    "--disable-avfilter",
    "--disable-swresample",
    "--disable-swscale",
    "--disable-postproc",
    "--enable-static",
    "--disable-shared",
    "--enable-avcodec",
    "--enable-avformat",
    "--enable-avutil",
    "--enable-demuxer=mov",
    "--enable-decoder=h264,aac,mp2",
    "--enable-parser=h264,aac,mpegaudio",
]


def run_msys(bash_exe: Path, name: str, lines) -> None:
    refuse_c(BUILD_TMP)
    BUILD_TMP.mkdir(parents=True, exist_ok=True)
    script = BUILD_TMP / f"{name}.sh"
    hdr = [
        "#!/usr/bin/env bash",
        "set -e",
        'export PATH="/mingw64/bin:/usr/bin:$PATH"',
        "export LC_ALL=C",
        f'export TEMP="{to_msys(BUILD_TMP)}"',
        'export TMP="$TEMP"',
        'export TMPDIR="$TEMP"',
    ]
    script.write_text("\n".join(hdr + list(lines)) + "\n", encoding="utf-8", newline="\n")
    env = dict(os.environ)
    env["MSYSTEM"] = "MINGW64"
    env["CHERE_INVOKING"] = "1"
    print(f"== Running {name}.sh ==", flush=True)
    r = subprocess.run([str(bash_exe), to_msys(script)], env=env)
    if r.returncode != 0:
        raise SystemExit(f"{name}.sh failed with rc={r.returncode}")


def check_outputs(prefix: Path) -> bool:
    return (
        (prefix / "lib" / "libavformat.a").is_file()
        and (prefix / "lib" / "libavcodec.a").is_file()
        and (prefix / "lib" / "libavutil.a").is_file()
        and (prefix / "include" / "libavcodec" / "avcodec.h").is_file()
    )


def ensure_ffmpeg_src(ff_src: Path) -> None:
    if (ff_src / "configure").is_file():
        return
    refuse_c(ff_src)
    ff_src.parent.mkdir(parents=True, exist_ok=True)
    print(f"== Cloning FFmpeg {FFMPEG_BRANCH} into {ff_src} ==", flush=True)
    r = subprocess.run([
        "git", "clone", "--depth", "1", "--branch", FFMPEG_BRANCH,
        FFMPEG_REPO, str(ff_src),
    ])
    if r.returncode != 0 or not (ff_src / "configure").is_file():
        raise SystemExit(f"Failed to clone FFmpeg into {ff_src}")


def build_host(bash_exe: Path, ff_src: Path, prefix: Path, force: bool) -> None:
    bdir = BUILD_TMP / "host"
    refuse_c(prefix)
    if not force and check_outputs(prefix):
        print(f"== Host FFmpeg already built at {prefix} ==")
        return
    if bdir.exists():
        shutil.rmtree(bdir)
    bdir.mkdir(parents=True, exist_ok=True)
    prefix.mkdir(parents=True, exist_ok=True)
    flags = " ".join(COMMON_FLAGS)
    run_msys(bash_exe, "ff_host", [
        f'cd "{to_msys(bdir)}"',
        f'"{to_msys(ff_src)}/configure" --prefix="{to_msys(prefix)}" '
        f'--cc=gcc --ar=ar --ranlib=ranlib {flags} '
        f'--extra-cflags="-O2 -ffunction-sections -fdata-sections"',
        'make -j"$(nproc)"',
        'make install',
    ])
    if not check_outputs(prefix):
        raise SystemExit(f"Host FFmpeg build missing outputs under {prefix}")
    print(f"== Host FFmpeg OK: {prefix} ==")


def patch_ffmpeg_dreamcast_tx(ff_src: Path) -> None:
    """Trim FFmpeg 7.1's 16.7 MB static FFT tables on __DREAMCAST__.

    AAC-LC only requires float transforms up to 2048 points; upstream
    tx_template.c unconditionally allocates 8192..2097152 tables across
    float, double, and int32 in static BSS, exceeding Dreamcast's 16 MB RAM.
    """
    sentinel = "/* AVCAST_DC_TX_TRIM */"

    tx_tpl = ff_src / "libavutil" / "tx_template.c"
    if tx_tpl.is_file():
        text = tx_tpl.read_text(encoding="utf-8")
        if sentinel not in text:
            old_tabs = (
                "#define SR_POW2_TABLES \\\n"
                "    SR_TABLE(8)        \\\n"
                "    SR_TABLE(16)       \\\n"
                "    SR_TABLE(32)       \\\n"
                "    SR_TABLE(64)       \\\n"
                "    SR_TABLE(128)      \\\n"
                "    SR_TABLE(256)      \\\n"
                "    SR_TABLE(512)      \\\n"
                "    SR_TABLE(1024)     \\\n"
                "    SR_TABLE(2048)     \\\n"
                "    SR_TABLE(4096)     \\\n"
                "    SR_TABLE(8192)     \\\n"
                "    SR_TABLE(16384)    \\\n"
                "    SR_TABLE(32768)    \\\n"
                "    SR_TABLE(65536)    \\\n"
                "    SR_TABLE(131072)   \\\n"
                "    SR_TABLE(262144)   \\\n"
                "    SR_TABLE(524288)   \\\n"
                "    SR_TABLE(1048576)   \\\n"
                "    SR_TABLE(2097152)   \\"
            )
            new_tabs = (
                f"{sentinel}\n"
                "#ifdef __DREAMCAST__\n"
                "#define SR_POW2_TABLES \\\n"
                "    SR_TABLE(8)        \\\n"
                "    SR_TABLE(16)       \\\n"
                "    SR_TABLE(32)       \\\n"
                "    SR_TABLE(64)       \\\n"
                "    SR_TABLE(128)      \\\n"
                "    SR_TABLE(256)      \\\n"
                "    SR_TABLE(512)      \\\n"
                "    SR_TABLE(1024)     \\\n"
                "    SR_TABLE(2048)     \\\n"
                "    SR_TABLE(4096)\n"
                "#else\n"
                + old_tabs.rstrip("\\")
                + "\n#endif"
            )
            old_decl = (
                "DECL_SR_CODELET(8192,4096,2048)\n"
                "DECL_SR_CODELET(16384,8192,4096)\n"
                "DECL_SR_CODELET(32768,16384,8192)\n"
                "DECL_SR_CODELET(65536,32768,16384)\n"
                "DECL_SR_CODELET(131072,65536,32768)\n"
                "DECL_SR_CODELET(262144,131072,65536)\n"
                "DECL_SR_CODELET(524288,262144,131072)\n"
                "DECL_SR_CODELET(1048576,524288,262144)\n"
                "DECL_SR_CODELET(2097152,1048576,524288)"
            )
            old_list = (
                "    &TX_NAME(ff_tx_fft8192_ns_def),\n"
                "    &TX_NAME(ff_tx_fft16384_ns_def),\n"
                "    &TX_NAME(ff_tx_fft32768_ns_def),\n"
                "    &TX_NAME(ff_tx_fft65536_ns_def),\n"
                "    &TX_NAME(ff_tx_fft131072_ns_def),\n"
                "    &TX_NAME(ff_tx_fft262144_ns_def),\n"
                "    &TX_NAME(ff_tx_fft524288_ns_def),\n"
                "    &TX_NAME(ff_tx_fft1048576_ns_def),\n"
                "    &TX_NAME(ff_tx_fft2097152_ns_def),"
            )
            if old_tabs not in text or old_decl not in text or old_list not in text:
                raise SystemExit("patch_ffmpeg_dreamcast_tx: unexpected tx_template.c layout")
            text = text.replace(old_tabs, new_tabs, 1)
            text = text.replace(old_decl, f"#ifndef __DREAMCAST__\n{old_decl}\n#endif", 1)
            text = text.replace(old_list, f"#ifndef __DREAMCAST__\n{old_list}\n#endif", 1)
            tx_tpl.write_text(text, encoding="utf-8", newline="\n")
            print("== Patched libavutil/tx_template.c for Dreamcast (cap at 4096) ==")

    tx_c = ff_src / "libavutil" / "tx.c"
    if tx_c.is_file():
        text = tx_c.read_text(encoding="utf-8")
        if sentinel not in text:
            old_lists = (
                "    ff_tx_codelet_list_double_c,\n"
                "    ff_tx_codelet_list_int32_c,"
            )
            if old_lists not in text:
                raise SystemExit("patch_ffmpeg_dreamcast_tx: unexpected tx.c layout")
            text = text.replace(
                old_lists,
                f"{sentinel}\n#ifndef __DREAMCAST__\n{old_lists}\n#endif",
                1,
            )
            tx_c.write_text(text, encoding="utf-8", newline="\n")
            print("== Patched libavutil/tx.c for Dreamcast (float-only codelets) ==")


def patch_ffmpeg_dreamcast_h264_qpel(ff_src: Path) -> None:
    """Replace 6-tap H.264 qpel multiplies (*20, *5) and 13-var register pressure
    with a multiplier-free shift-add 6-register sliding window on __DREAMCAST__.

    Measured on Dreamcast SH-4 hardware (640x480, 1,200 MBs): 50.5 ms -> 29.8 ms
    (1.70x speedup, -20.7 ms/frame) with bit-exact output across all bit depths.
    """
    sentinel = "/* AVCAST_DC_H264_QPEL */"
    qpel_tpl = ff_src / "libavcodec" / "h264qpel_template.c"
    if not qpel_tpl.is_file():
        return
    raw = qpel_tpl.read_text(encoding="utf-8")
    if sentinel in raw:
        return

    text = raw.replace("\r\n", "\n")
    start_marker = "#define H264_LOWPASS(OPNAME, OP, OP2) \\\n"
    end_marker = "#define H264_MC(OPNAME, SIZE) \\\n"
    i0 = text.find(start_marker)
    i1 = text.find(end_marker)
    if i0 < 0 or i1 < 0 or i1 <= i0:
        raise SystemExit("patch_ffmpeg_dreamcast_h264_qpel: unexpected h264qpel_template.c layout")

    orig_macro = text[i0:i1]
    dc_macro = r"""/* AVCAST_DC_H264_QPEL */
#ifndef AVCAST_DC_TAP6_DEFINED
#define AVCAST_DC_TAP6_DEFINED
#ifdef __DREAMCAST__
static av_always_inline int avcast_dc_tap6(int a, int b, int c, int d, int e, int f)
{
    const int t = (int)((unsigned)(c + d) << 2) - (b + e);
    return t + (int)((unsigned)t << 2) + a + f;
}
#endif
#endif

#ifdef __DREAMCAST__
#define H264_LOWPASS(OPNAME, OP, OP2) \
static av_unused void FUNC(OPNAME ## h264_qpel2_h_lowpass)(uint8_t *p_dst, const uint8_t *restrict p_src, int dstStride, int srcStride)\
{\
    const int h=2;\
    INIT_CLIP\
    int i;\
    pixel *dst = (pixel*)p_dst;\
    const pixel *restrict src = (const pixel*)p_src;\
    dstStride >>= sizeof(pixel)-1;\
    srcStride >>= sizeof(pixel)-1;\
    for(i=0; i<h; i++)\
    {\
        int s0=src[-2], s1=src[-1], s2=src[0], s3=src[1], s4=src[2], s5=src[3];\
        OP(dst[0], avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); s0=src[4];\
        OP(dst[1], avcast_dc_tap6(s1, s2, s3, s4, s5, s0));\
        dst+=dstStride;\
        src+=srcStride;\
    }\
}\
\
static av_unused void FUNC(OPNAME ## h264_qpel2_v_lowpass)(uint8_t *_dst, const uint8_t *restrict _src, int dstStride, int srcStride)\
{\
    const int w=2;\
    INIT_CLIP\
    int i;\
    pixel *dst = (pixel*)_dst;\
    const pixel *restrict src = (const pixel*)_src;\
    dstStride >>= sizeof(pixel)-1;\
    srcStride >>= sizeof(pixel)-1;\
    for(i=0; i<w; i++)\
    {\
        const pixel *sp = src - 2*srcStride;\
        pixel *dp = dst;\
        int s0, s1, s2, s3, s4, s5;\
        s0 = *sp; sp += srcStride;\
        s1 = *sp; sp += srcStride;\
        s2 = *sp; sp += srcStride;\
        s3 = *sp; sp += srcStride;\
        s4 = *sp; sp += srcStride;\
        s5 = *sp; sp += srcStride;\
        OP(*dp, avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); dp += dstStride; s0 = *sp;\
        OP(*dp, avcast_dc_tap6(s1, s2, s3, s4, s5, s0));\
        dst++;\
        src++;\
    }\
}\
\
static av_unused void FUNC(OPNAME ## h264_qpel2_hv_lowpass)(uint8_t *_dst, pixeltmp *tmp, const uint8_t *restrict _src, int dstStride, int tmpStride, int srcStride)\
{\
    const int h=2;\
    const int w=2;\
    const int pad = (BIT_DEPTH == 10) ? (-10 * ((1<<BIT_DEPTH)-1)) : 0;\
    INIT_CLIP\
    int i;\
    pixel *dst = (pixel*)_dst;\
    const pixel *restrict src = (const pixel*)_src;\
    dstStride >>= sizeof(pixel)-1;\
    srcStride >>= sizeof(pixel)-1;\
    src -= 2*srcStride;\
    for(i=0; i<h+5; i++)\
    {\
        int s0=src[-2], s1=src[-1], s2=src[0], s3=src[1], s4=src[2], s5=src[3];\
        tmp[0] = avcast_dc_tap6(s0, s1, s2, s3, s4, s5) + pad; s0=src[4];\
        tmp[1] = avcast_dc_tap6(s1, s2, s3, s4, s5, s0) + pad;\
        tmp+=tmpStride;\
        src+=srcStride;\
    }\
    tmp -= tmpStride*(h+5-2);\
    for(i=0; i<w; i++)\
    {\
        const pixeltmp *tp = tmp - 2*tmpStride;\
        pixel *dp = dst;\
        int s0, s1, s2, s3, s4, s5;\
        s0 = *tp - pad; tp += tmpStride;\
        s1 = *tp - pad; tp += tmpStride;\
        s2 = *tp - pad; tp += tmpStride;\
        s3 = *tp - pad; tp += tmpStride;\
        s4 = *tp - pad; tp += tmpStride;\
        s5 = *tp - pad; tp += tmpStride;\
        OP2(*dp, avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); dp += dstStride; s0 = *tp - pad;\
        OP2(*dp, avcast_dc_tap6(s1, s2, s3, s4, s5, s0));\
        dst++;\
        tmp++;\
    }\
}\
static void FUNC(OPNAME ## h264_qpel4_h_lowpass)(uint8_t *_dst, const uint8_t *restrict _src, int dstStride, int srcStride)\
{\
    const int h=4;\
    INIT_CLIP\
    int i;\
    pixel *dst = (pixel*)_dst;\
    const pixel *restrict src = (const pixel*)_src;\
    dstStride >>= sizeof(pixel)-1;\
    srcStride >>= sizeof(pixel)-1;\
    for(i=0; i<h; i++)\
    {\
        int s0=src[-2], s1=src[-1], s2=src[0], s3=src[1], s4=src[2], s5=src[3];\
        OP(dst[0], avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); s0=src[4];\
        OP(dst[1], avcast_dc_tap6(s1, s2, s3, s4, s5, s0)); s1=src[5];\
        OP(dst[2], avcast_dc_tap6(s2, s3, s4, s5, s0, s1)); s2=src[6];\
        OP(dst[3], avcast_dc_tap6(s3, s4, s5, s0, s1, s2));\
        dst+=dstStride;\
        src+=srcStride;\
    }\
}\
\
static void FUNC(OPNAME ## h264_qpel4_v_lowpass)(uint8_t *_dst, const uint8_t *restrict _src, int dstStride, int srcStride)\
{\
    const int w=4;\
    INIT_CLIP\
    int i;\
    pixel *dst = (pixel*)_dst;\
    const pixel *restrict src = (const pixel*)_src;\
    dstStride >>= sizeof(pixel)-1;\
    srcStride >>= sizeof(pixel)-1;\
    for(i=0; i<w; i++)\
    {\
        const pixel *sp = src - 2*srcStride;\
        pixel *dp = dst;\
        int s0, s1, s2, s3, s4, s5;\
        s0 = *sp; sp += srcStride;\
        s1 = *sp; sp += srcStride;\
        s2 = *sp; sp += srcStride;\
        s3 = *sp; sp += srcStride;\
        s4 = *sp; sp += srcStride;\
        s5 = *sp; sp += srcStride;\
        OP(*dp, avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); dp += dstStride; s0 = *sp; sp += srcStride;\
        OP(*dp, avcast_dc_tap6(s1, s2, s3, s4, s5, s0)); dp += dstStride; s1 = *sp; sp += srcStride;\
        OP(*dp, avcast_dc_tap6(s2, s3, s4, s5, s0, s1)); dp += dstStride; s2 = *sp;\
        OP(*dp, avcast_dc_tap6(s3, s4, s5, s0, s1, s2));\
        dst++;\
        src++;\
    }\
}\
\
static void FUNC(OPNAME ## h264_qpel4_hv_lowpass)(uint8_t *_dst, pixeltmp *tmp, const uint8_t *restrict _src, int dstStride, int tmpStride, int srcStride)\
{\
    const int h=4;\
    const int w=4;\
    const int pad = (BIT_DEPTH == 10) ? (-10 * ((1<<BIT_DEPTH)-1)) : 0;\
    INIT_CLIP\
    int i;\
    pixel *dst = (pixel*)_dst;\
    const pixel *restrict src = (const pixel*)_src;\
    dstStride >>= sizeof(pixel)-1;\
    srcStride >>= sizeof(pixel)-1;\
    src -= 2*srcStride;\
    for(i=0; i<h+5; i++)\
    {\
        int s0=src[-2], s1=src[-1], s2=src[0], s3=src[1], s4=src[2], s5=src[3];\
        tmp[0] = avcast_dc_tap6(s0, s1, s2, s3, s4, s5) + pad; s0=src[4];\
        tmp[1] = avcast_dc_tap6(s1, s2, s3, s4, s5, s0) + pad; s1=src[5];\
        tmp[2] = avcast_dc_tap6(s2, s3, s4, s5, s0, s1) + pad; s2=src[6];\
        tmp[3] = avcast_dc_tap6(s3, s4, s5, s0, s1, s2) + pad;\
        tmp+=tmpStride;\
        src+=srcStride;\
    }\
    tmp -= tmpStride*(h+5-2);\
    for(i=0; i<w; i++)\
    {\
        const pixeltmp *tp = tmp - 2*tmpStride;\
        pixel *dp = dst;\
        int s0, s1, s2, s3, s4, s5;\
        s0 = *tp - pad; tp += tmpStride;\
        s1 = *tp - pad; tp += tmpStride;\
        s2 = *tp - pad; tp += tmpStride;\
        s3 = *tp - pad; tp += tmpStride;\
        s4 = *tp - pad; tp += tmpStride;\
        s5 = *tp - pad; tp += tmpStride;\
        OP2(*dp, avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); dp += dstStride; s0 = *tp - pad; tp += tmpStride;\
        OP2(*dp, avcast_dc_tap6(s1, s2, s3, s4, s5, s0)); dp += dstStride; s1 = *tp - pad; tp += tmpStride;\
        OP2(*dp, avcast_dc_tap6(s2, s3, s4, s5, s0, s1)); dp += dstStride; s2 = *tp - pad;\
        OP2(*dp, avcast_dc_tap6(s3, s4, s5, s0, s1, s2));\
        dst++;\
        tmp++;\
    }\
}\
\
static void FUNC(OPNAME ## h264_qpel8_h_lowpass)(uint8_t *_dst, const uint8_t *restrict _src, int dstStride, int srcStride)\
{\
    const int h=8;\
    INIT_CLIP\
    int i;\
    pixel *dst = (pixel*)_dst;\
    const pixel *restrict src = (const pixel*)_src;\
    dstStride >>= sizeof(pixel)-1;\
    srcStride >>= sizeof(pixel)-1;\
    for(i=0; i<h; i++)\
    {\
        int s0=src[-2], s1=src[-1], s2=src[0], s3=src[1], s4=src[2], s5=src[3];\
        OP(dst[0], avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); s0=src[4];\
        OP(dst[1], avcast_dc_tap6(s1, s2, s3, s4, s5, s0)); s1=src[5];\
        OP(dst[2], avcast_dc_tap6(s2, s3, s4, s5, s0, s1)); s2=src[6];\
        OP(dst[3], avcast_dc_tap6(s3, s4, s5, s0, s1, s2)); s3=src[7];\
        OP(dst[4], avcast_dc_tap6(s4, s5, s0, s1, s2, s3)); s4=src[8];\
        OP(dst[5], avcast_dc_tap6(s5, s0, s1, s2, s3, s4)); s5=src[9];\
        OP(dst[6], avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); s0=src[10];\
        OP(dst[7], avcast_dc_tap6(s1, s2, s3, s4, s5, s0));\
        dst+=dstStride;\
        src+=srcStride;\
    }\
}\
\
static void FUNC(OPNAME ## h264_qpel8_v_lowpass)(uint8_t *_dst, const uint8_t *restrict _src, int dstStride, int srcStride)\
{\
    const int w=8;\
    INIT_CLIP\
    int i;\
    pixel *dst = (pixel*)_dst;\
    const pixel *restrict src = (const pixel*)_src;\
    dstStride >>= sizeof(pixel)-1;\
    srcStride >>= sizeof(pixel)-1;\
    for(i=0; i<w; i++)\
    {\
        const pixel *sp = src - 2*srcStride;\
        pixel *dp = dst;\
        int s0, s1, s2, s3, s4, s5;\
        s0 = *sp; sp += srcStride;\
        s1 = *sp; sp += srcStride;\
        s2 = *sp; sp += srcStride;\
        s3 = *sp; sp += srcStride;\
        s4 = *sp; sp += srcStride;\
        s5 = *sp; sp += srcStride;\
        OP(*dp, avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); dp += dstStride; s0 = *sp; sp += srcStride;\
        OP(*dp, avcast_dc_tap6(s1, s2, s3, s4, s5, s0)); dp += dstStride; s1 = *sp; sp += srcStride;\
        OP(*dp, avcast_dc_tap6(s2, s3, s4, s5, s0, s1)); dp += dstStride; s2 = *sp; sp += srcStride;\
        OP(*dp, avcast_dc_tap6(s3, s4, s5, s0, s1, s2)); dp += dstStride; s3 = *sp; sp += srcStride;\
        OP(*dp, avcast_dc_tap6(s4, s5, s0, s1, s2, s3)); dp += dstStride; s4 = *sp; sp += srcStride;\
        OP(*dp, avcast_dc_tap6(s5, s0, s1, s2, s3, s4)); dp += dstStride; s5 = *sp; sp += srcStride;\
        OP(*dp, avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); dp += dstStride; s0 = *sp;\
        OP(*dp, avcast_dc_tap6(s1, s2, s3, s4, s5, s0));\
        dst++;\
        src++;\
    }\
}\
\
static void FUNC(OPNAME ## h264_qpel8_hv_lowpass)(uint8_t *_dst, pixeltmp *tmp, const uint8_t *restrict _src, int dstStride, int tmpStride, int srcStride)\
{\
    const int h=8;\
    const int w=8;\
    const int pad = (BIT_DEPTH == 10) ? (-10 * ((1<<BIT_DEPTH)-1)) : 0;\
    INIT_CLIP\
    int i;\
    pixel *dst = (pixel*)_dst;\
    const pixel *restrict src = (const pixel*)_src;\
    dstStride >>= sizeof(pixel)-1;\
    srcStride >>= sizeof(pixel)-1;\
    src -= 2*srcStride;\
    for(i=0; i<h+5; i++)\
    {\
        int s0=src[-2], s1=src[-1], s2=src[0], s3=src[1], s4=src[2], s5=src[3];\
        tmp[0] = avcast_dc_tap6(s0, s1, s2, s3, s4, s5) + pad; s0=src[4];\
        tmp[1] = avcast_dc_tap6(s1, s2, s3, s4, s5, s0) + pad; s1=src[5];\
        tmp[2] = avcast_dc_tap6(s2, s3, s4, s5, s0, s1) + pad; s2=src[6];\
        tmp[3] = avcast_dc_tap6(s3, s4, s5, s0, s1, s2) + pad; s3=src[7];\
        tmp[4] = avcast_dc_tap6(s4, s5, s0, s1, s2, s3) + pad; s4=src[8];\
        tmp[5] = avcast_dc_tap6(s5, s0, s1, s2, s3, s4) + pad; s5=src[9];\
        tmp[6] = avcast_dc_tap6(s0, s1, s2, s3, s4, s5) + pad; s0=src[10];\
        tmp[7] = avcast_dc_tap6(s1, s2, s3, s4, s5, s0) + pad;\
        tmp+=tmpStride;\
        src+=srcStride;\
    }\
    tmp -= tmpStride*(h+5-2);\
    for(i=0; i<w; i++)\
    {\
        const pixeltmp *tp = tmp - 2*tmpStride;\
        pixel *dp = dst;\
        int s0, s1, s2, s3, s4, s5;\
        s0 = *tp - pad; tp += tmpStride;\
        s1 = *tp - pad; tp += tmpStride;\
        s2 = *tp - pad; tp += tmpStride;\
        s3 = *tp - pad; tp += tmpStride;\
        s4 = *tp - pad; tp += tmpStride;\
        s5 = *tp - pad; tp += tmpStride;\
        OP2(*dp, avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); dp += dstStride; s0 = *tp - pad; tp += tmpStride;\
        OP2(*dp, avcast_dc_tap6(s1, s2, s3, s4, s5, s0)); dp += dstStride; s1 = *tp - pad; tp += tmpStride;\
        OP2(*dp, avcast_dc_tap6(s2, s3, s4, s5, s0, s1)); dp += dstStride; s2 = *tp - pad; tp += tmpStride;\
        OP2(*dp, avcast_dc_tap6(s3, s4, s5, s0, s1, s2)); dp += dstStride; s3 = *tp - pad; tp += tmpStride;\
        OP2(*dp, avcast_dc_tap6(s4, s5, s0, s1, s2, s3)); dp += dstStride; s4 = *tp - pad; tp += tmpStride;\
        OP2(*dp, avcast_dc_tap6(s5, s0, s1, s2, s3, s4)); dp += dstStride; s5 = *tp - pad; tp += tmpStride;\
        OP2(*dp, avcast_dc_tap6(s0, s1, s2, s3, s4, s5)); dp += dstStride; s0 = *tp - pad;\
        OP2(*dp, avcast_dc_tap6(s1, s2, s3, s4, s5, s0));\
        dst++;\
        tmp++;\
    }\
}\
\
static void FUNC(OPNAME ## h264_qpel16_v_lowpass)(uint8_t *dst, const uint8_t *restrict src, int dstStride, int srcStride)\
{\
    FUNC(OPNAME ## h264_qpel8_v_lowpass)(dst                , src                , dstStride, srcStride);\
    FUNC(OPNAME ## h264_qpel8_v_lowpass)(dst+8*sizeof(pixel), src+8*sizeof(pixel), dstStride, srcStride);\
    src += 8*srcStride;\
    dst += 8*dstStride;\
    FUNC(OPNAME ## h264_qpel8_v_lowpass)(dst                , src                , dstStride, srcStride);\
    FUNC(OPNAME ## h264_qpel8_v_lowpass)(dst+8*sizeof(pixel), src+8*sizeof(pixel), dstStride, srcStride);\
}\
\
static void FUNC(OPNAME ## h264_qpel16_h_lowpass)(uint8_t *dst, const uint8_t *restrict src, int dstStride, int srcStride)\
{\
    FUNC(OPNAME ## h264_qpel8_h_lowpass)(dst                , src                , dstStride, srcStride);\
    FUNC(OPNAME ## h264_qpel8_h_lowpass)(dst+8*sizeof(pixel), src+8*sizeof(pixel), dstStride, srcStride);\
    src += 8*srcStride;\
    dst += 8*dstStride;\
    FUNC(OPNAME ## h264_qpel8_h_lowpass)(dst                , src                , dstStride, srcStride);\
    FUNC(OPNAME ## h264_qpel8_h_lowpass)(dst+8*sizeof(pixel), src+8*sizeof(pixel), dstStride, srcStride);\
}\
\
static void FUNC(OPNAME ## h264_qpel16_hv_lowpass)(uint8_t *dst, pixeltmp *tmp, const uint8_t *restrict src, int dstStride, int tmpStride, int srcStride){\
    FUNC(OPNAME ## h264_qpel8_hv_lowpass)(dst                , tmp  , src                , dstStride, tmpStride, srcStride);\
    FUNC(OPNAME ## h264_qpel8_hv_lowpass)(dst+8*sizeof(pixel), tmp+8, src+8*sizeof(pixel), dstStride, tmpStride, srcStride);\
    src += 8*srcStride;\
    dst += 8*dstStride;\
    FUNC(OPNAME ## h264_qpel8_hv_lowpass)(dst                , tmp  , src                , dstStride, tmpStride, srcStride);\
    FUNC(OPNAME ## h264_qpel8_hv_lowpass)(dst+8*sizeof(pixel), tmp+8, src+8*sizeof(pixel), dstStride, tmpStride, srcStride);\
}\

#else
"""
    patched = text[:i0] + dc_macro + orig_macro + "#endif /* __DREAMCAST__ */\n\n" + text[i1:]
    qpel_tpl.write_text(patched, encoding="utf-8", newline="\n")
    print("== Patched libavcodec/h264qpel_template.c for Dreamcast (shift-add 6-reg qpel) ==")


def patch_ffmpeg_dreamcast_local_index(ff_src: Path) -> None:
    """Skip ff_configure_buffers_for_index() on __DREAMCAST__.

    Because minimal FFmpeg builds with --disable-everything --disable-network,
    the 'file' URLProtocol is absent so avio_find_protocol_name() returns NULL.
    Upstream seek.c then treats local custom-IO MP4s as network streams, running
    a >2s O(N) 64-bit rescale loop over ~180k+ entries on full-length movies
    (tripping the watchdog) and reallocating s->pb->buffer to megabytes of RAM.
    """
    sentinel = "/* AVCAST_DC_LOCAL_INDEX */"
    seek_c = ff_src / "libavformat" / "seek.c"
    if not seek_c.is_file():
        return
    raw = seek_c.read_text(encoding="utf-8")
    if sentinel in raw:
        return

    text = raw.replace("\r\n", "\n")
    target = (
        "void ff_configure_buffers_for_index(AVFormatContext *s, int64_t time_tolerance)\n"
        "{\n"
    )
    if target not in text:
        raise SystemExit("patch_ffmpeg_dreamcast_local_index: unexpected seek.c layout")
    replacement = (
        target
        + f"    {sentinel}\n"
        + "#ifdef __DREAMCAST__\n"
        + "    (void)s;\n"
        + "    (void)time_tolerance;\n"
        + "    return;\n"
        + "#else\n"
    )
    end_marker = "    ctx->short_seek_threshold = FFMAX(ctx->short_seek_threshold, skip);\n}\n"
    if end_marker not in text:
        raise SystemExit("patch_ffmpeg_dreamcast_local_index: unexpected seek.c function end")
    text = text.replace(target, replacement, 1)
    text = text.replace(
        end_marker,
        "    ctx->short_seek_threshold = FFMAX(ctx->short_seek_threshold, skip);\n#endif\n}\n",
        1,
    )
    seek_c.write_text(text, encoding="utf-8", newline="\n")
    print("== Patched libavformat/seek.c for Dreamcast (skip network index buffer scan) ==")


def patch_ffmpeg_dreamcast_h264_skip_idct(ff_src: Path) -> None:
    """Honor avctx->skip_idct in FFmpeg H.264 macroblock reconstruction on __DREAMCAST__.

    Upstream FFmpeg h264_mb_template.c ignores avctx->skip_idct completely, so
    Baseline H.264 streams (zero B-frames, all P-frames are reference frames)
    had no dynamic quality lever. On __DREAMCAST__:
      - skip_idct >= AVDISCARD_NONINTRA (!IS_INTRA): skip luma+chroma residual IDCT
      - skip_idct >= AVDISCARD_BIDIR    (!IS_INTRA): skip chroma residual IDCT
      - skip_idct >= AVDISCARD_ALL      (IS_INTRA):  skip chroma residual IDCT
    Always clears skipped sl->mb entries so CAVLC/CABAC next-MB assumptions hold.
    """
    sentinel = "/* AVCAST_DC_H264_SKIP_IDCT */"
    mb_tpl = ff_src / "libavcodec" / "h264_mb_template.c"
    if not mb_tpl.is_file():
        return
    raw = mb_tpl.read_text(encoding="utf-8")
    if sentinel in raw:
        return

    text = raw.replace("\r\n", "\n")
    target = (
        "        hl_decode_mb_idct_luma(h, sl, mb_type, SIMPLE, transform_bypass,\n"
        "                               PIXEL_SHIFT, block_offset, linesize, dest_y, 0);\n"
        "\n"
        "        if ((SIMPLE || !CONFIG_GRAY || !(h->flags & AV_CODEC_FLAG_GRAY)) &&\n"
        "            (sl->cbp & 0x30)) {"
    )
    if target not in text:
        raise SystemExit("patch_ffmpeg_dreamcast_h264_skip_idct: unexpected h264_mb_template.c layout")

    replacement = (
        f"        {sentinel}\n"
        "#ifdef __DREAMCAST__\n"
        "        if (!IS_INTRA(mb_type) && h->avctx->skip_idct >= AVDISCARD_NONINTRA) {\n"
        "            memset(sl->mb, 0, sizeof(sl->mb));\n"
        "            return;\n"
        "        }\n"
        "#endif\n"
        "        hl_decode_mb_idct_luma(h, sl, mb_type, SIMPLE, transform_bypass,\n"
        "                               PIXEL_SHIFT, block_offset, linesize, dest_y, 0);\n"
        "\n"
        "#ifdef __DREAMCAST__\n"
        "        if (((!IS_INTRA(mb_type) && h->avctx->skip_idct >= AVDISCARD_BIDIR) ||\n"
        "             h->avctx->skip_idct >= AVDISCARD_ALL) && (sl->cbp & 0x30)) {\n"
        "            memset(sl->mb + (16 * 16 << PIXEL_SHIFT), 0,\n"
        "                   (size_t)(16 * 16 * 2) << (PIXEL_SHIFT + 1));\n"
        "        } else\n"
        "#endif\n"
        "        if ((SIMPLE || !CONFIG_GRAY || !(h->flags & AV_CODEC_FLAG_GRAY)) &&\n"
        "            (sl->cbp & 0x30)) {"
    )
    mb_tpl.write_text(text.replace(target, replacement, 1), encoding="utf-8", newline="\n")
    print("== Patched libavcodec/h264_mb_template.c for Dreamcast (skip_idct Q1..Q3) ==")


def build_dc(bash_exe: Path, kos_base: Path, ff_src: Path, prefix: Path,
             force: bool, rebuild_tx: bool = False, rebuild_qpel: bool = False,
             rebuild_seek: bool = False, rebuild_mb: bool = False) -> None:
    bdir = BUILD_TMP / "dc"
    refuse_c(prefix)
    if (rebuild_tx or rebuild_qpel or rebuild_seek or rebuild_mb) and not force:
        rm_targets = []
        if rebuild_qpel and (bdir / "libavcodec" / "h264qpel.o").is_file():
            rm_targets.extend(["libavcodec/h264qpel.o", "libavcodec/libavcodec.a"])
        if rebuild_mb and (bdir / "libavcodec" / "h264_mb.o").is_file():
            rm_targets.extend(["libavcodec/h264_mb.o", "libavcodec/libavcodec.a"])
        if rebuild_seek and (bdir / "libavformat" / "seek.o").is_file():
            rm_targets.extend(["libavformat/seek.o", "libavformat/libavformat.a"])
        if rebuild_tx and (bdir / "libavutil" / "tx.o").is_file():
            rm_targets.extend([
                "libavutil/tx.o", "libavutil/tx_float.o",
                "libavutil/tx_double.o", "libavutil/tx_int32.o",
                "libavutil/libavutil.a",
            ])
        if rm_targets:
            run_msys(bash_exe, "ff_dc_inc", [
                f'export KOS_BASE="{to_msys(kos_base)}"',
                '. "$KOS_BASE/environ.sh" >/dev/null',
                'export LC_ALL=C',
                f'cd "{to_msys(bdir)}"',
                'rm -f ' + " ".join(rm_targets),
                'make -j"$(nproc)"',
                'make install',
            ])
            if not check_outputs(prefix):
                raise SystemExit(f"DC FFmpeg incremental rebuild missing outputs under {prefix}")
            print(f"== DC FFmpeg incremental rebuild OK: {prefix} ==")
            return
    if not force and check_outputs(prefix):
        print(f"== DC FFmpeg already built at {prefix} ==")
        return
    if bdir.exists():
        shutil.rmtree(bdir)
    bdir.mkdir(parents=True, exist_ok=True)
    prefix.mkdir(parents=True, exist_ok=True)
    flags = " ".join(COMMON_FLAGS)
    run_msys(bash_exe, "ff_dc", [
        f'export KOS_BASE="{to_msys(kos_base)}"',
        '. "$KOS_BASE/environ.sh" >/dev/null',
        'export LC_ALL=C',
        'case " $KOS_CFLAGS " in *" -m4-single-only "*) echo "ERROR: -m4-single-only detected. Rebuild KOS with -m4-single under MSYSTEM=MINGW64."; exit 1;; esac',
        'case " $KOS_CFLAGS " in *" -m4-single "*) ;; *) echo "ERROR: missing -m4-single in KOS_CFLAGS."; exit 1;; esac',
        f'cd "{to_msys(bdir)}"',
        # NOTE: Pass --extra-ldflags="" with --cc=kos-cc because kos-cc already
        # injects $KOS_LDFLAGS (passing it again duplicates shlelf.xc and fails ld).
        f'"{to_msys(ff_src)}/configure" --prefix="{to_msys(prefix)}" '
        f'--enable-cross-compile --arch=generic --target-os=none --cross-prefix=sh-elf- '
        f'--cc=kos-cc --ar=sh-elf-ar --ranlib=sh-elf-ranlib --strip=sh-elf-strip '
        f'--nm=sh-elf-nm {flags} '
        f'--extra-cflags="$KOS_CFLAGS -O3 -ffast-math -fno-math-errno -funroll-loops -ffunction-sections -fdata-sections -Wno-error -Wno-incompatible-pointer-types" '
        f'--extra-ldflags=""',
        'make -j"$(nproc)"',
        'make install',
    ])
    if not check_outputs(prefix):
        raise SystemExit(f"DC FFmpeg build missing outputs under {prefix}")
    print(f"== DC FFmpeg OK: {prefix} ==")


def main() -> None:
    ap = argparse.ArgumentParser(description="Build minimal static FFmpeg for AVCast.")
    ap.add_argument("--force", action="store_true", help="Rebuild even if outputs already exist")
    ap.add_argument("--rebuild-tx", action="store_true", help="Incrementally rebuild trimmed Dreamcast libavutil/tx*")
    ap.add_argument("--rebuild-qpel", action="store_true", help="Incrementally rebuild Dreamcast libavcodec/h264qpel.o")
    ap.add_argument("--rebuild-seek", action="store_true", help="Incrementally rebuild Dreamcast libavformat/seek.o")
    ap.add_argument("--rebuild-mb", action="store_true", help="Incrementally rebuild Dreamcast libavcodec/h264_mb.o")
    ap.add_argument("--host-only", action="store_true", help="Build only host FFmpeg")
    ap.add_argument("--dc-only", action="store_true", help="Build only Dreamcast FFmpeg")
    args = ap.parse_args()

    cfg = load_config(CFG_PATH)
    default_tp = ROOT.parent / "third_party"
    ff_src = Path(cfg.get("FFMPEG_SRC_DIR", str(default_tp / "ffmpeg-src")))
    ff_host = Path(cfg.get("FFMPEG_HOST_DIR", str(default_tp / "ffmpeg-avcast" / "host")))
    ff_dc = Path(cfg.get("FFMPEG_DC_DIR", str(default_tp / "ffmpeg-avcast" / "dc")))
    kos_base = Path(cfg.get("KOS_BASE", str(ROOT.parent / "KallistiOS")))
    bash_exe = Path(cfg.get("MSYS2_BASH", r"C:\msys64\usr\bin\bash.exe"))

    if not bash_exe.is_file():
        raise SystemExit(f"Missing MSYS2 bash at {bash_exe}")

    ensure_ffmpeg_src(ff_src)
    patch_ffmpeg_dreamcast_tx(ff_src)
    patch_ffmpeg_dreamcast_h264_qpel(ff_src)
    patch_ffmpeg_dreamcast_local_index(ff_src)
    patch_ffmpeg_dreamcast_h264_skip_idct(ff_src)
    if not args.dc_only:
        build_host(bash_exe, ff_src, ff_host, args.force)
    if not args.host_only:
        build_dc(bash_exe, kos_base, ff_src, ff_dc, args.force,
                 args.rebuild_tx, args.rebuild_qpel, args.rebuild_seek, args.rebuild_mb)
    print("DONE: minimal FFmpeg built.")


if __name__ == "__main__":
    main()
