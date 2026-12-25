#!/usr/bin/env python3
"""Render a gameplay video as a live 4-screen CBR reconstruction demo.

For every source frame the output shows a 2x2 technical breakdown:

    [ 1 GROUND TRUTH REFERENCE        ] [ 2 ACTIVE CHECKERBOARD SAMPLES   ]
    [ 3 TEMPORAL HISTORY SAMPLES      ] [ 4 CBR RECONSTRUCTED OUTPUT      ]

Panel 2 keeps active pixels where ((x ^ y) & 1) == frame parity; Panel 3 shows
the complementary 50% from the previous reconstructed frame (temporal history).
Panel 4 resolves active samples + temporal history with a 4-neighbor cardinal
spatial fallback on disocclusion, mirroring cbr_reconstruct.comp. Each panel
carries a compact synced x10 nearest-neighbour pixel zoom inset.

Usage:
    python scripts/video_cbr_4screen_demo.py INPUT.mp4 --out docs/assets/cbr_video_demo
    python scripts/video_cbr_4screen_demo.py INPUT.mp4 --preview 3

Outputs <out>.mp4 (full-rate H.264) and <out>.gif (4s, 800px, 10fps,
palette-optimized, generated from the finished MP4 -- never in-place).
"""

from __future__ import annotations

import argparse
import functools
import os
import shutil
import subprocess

import cv2
import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

TITLE_H, LABEL_H, PAD = 56, 34, 10
ZOOM_CROP, ZOOM_SCALE = 16, 10
ZOOM_BOX = ZOOM_CROP * ZOOM_SCALE  # 16x16px crop -> 160x160 inset (x10)
ZOOM_HDR_H = 18


_MASK_CACHE: dict[tuple[int, int], tuple[np.ndarray, np.ndarray]] = {}


@functools.lru_cache(maxsize=None)
def load_font(size: int) -> ImageFont.ImageFont:
    for name in ("arial.ttf", "segoeui.ttf", "DejaVuSans.ttf"):
        try:
            return ImageFont.truetype(name, size)
        except OSError:
            continue
    return ImageFont.load_default()


def parity_masks(w: int, h: int) -> tuple[np.ndarray, np.ndarray]:
    """masks[0] = parity-0 set, masks[1] = parity-1 set (exact complements)."""
    key = (w, h)
    hit = _MASK_CACHE.get(key)
    if hit is not None:
        return hit
    y, x = np.mgrid[0:h, 0:w]
    m0 = (((x ^ y) & 1) == 0)
    out = (m0, ~m0)
    _MASK_CACHE[key] = out
    return out


def canvas_size(panel_w: int, panel_h: int) -> tuple[int, int]:
    """Single source of truth for canvas dims (compose + ffmpeg -s)."""
    w = PAD + (panel_w + PAD) * 2
    h = TITLE_H + PAD + (LABEL_H + panel_h) * 2 + PAD
    return w, h


def spatial_fill(src_bgr: np.ndarray, active: np.ndarray) -> np.ndarray:
    """Fill inactive pixels from 4 cardinal neighbours (all active in CBR)."""
    s = src_bgr.astype(np.uint16)
    acc = np.zeros_like(s)
    acc[1:] += s[:-1];  acc[0] += s[0]
    acc[:-1] += s[1:];  acc[-1] += s[-1]
    acc[:, 1:] += s[:, :-1];  acc[:, 0] += s[:, 0]
    acc[:, :-1] += s[:, 1:];  acc[:, -1] += s[:, -1]
    avg = (acc >> 2).astype(np.uint8)
    out = src_bgr.copy()
    out[~active] = avg[~active]
    return out


def cbr_resolve(src_bgr: np.ndarray, parity: int, history_bgr: np.ndarray | None,
                masks: tuple[np.ndarray, np.ndarray],
                threshold: int = 28) -> np.ndarray:
    """Panel 4: X now + Y history, spatial fallback on disocclusion.

    Frame 0 (no history) is filled purely spatially.
    """
    cur_x = masks[parity]
    if history_bgr is None:
        return spatial_fill(src_bgr, cur_x)
    spatial = spatial_fill(src_bgr, cur_x)
    d = np.abs(spatial.astype(np.int16) - history_bgr.astype(np.int16))
    use_spatial = (~cur_x) & ((d[..., 0] > threshold) | (d[..., 1] > threshold) | (d[..., 2] > threshold))
    out = np.where(cur_x[..., None], src_bgr, history_bgr)
    out[use_spatial] = spatial[use_spatial]
    return out.astype(np.uint8, copy=False)


def add_zoom_inset(pil: Image.Image, crop_bgr: np.ndarray,
                   px: int, py: int, panel_w: int, panel_h: int) -> None:
    """Paste a compact synced x10 nearest-neighbour zoom of a 16x16 crop."""
    zoom = Image.fromarray(cv2.cvtColor(crop_bgr, cv2.COLOR_BGR2RGB)).resize(
        (ZOOM_BOX, ZOOM_BOX), Image.NEAREST)
    zd = ImageDraw.Draw(zoom)
    for i in range(1, ZOOM_CROP):
        pos = i * ZOOM_SCALE
        zd.line([(pos, 0), (pos, ZOOM_BOX)], fill=(48, 52, 64), width=1)
        zd.line([(0, pos), (ZOOM_BOX, pos)], fill=(48, 52, 64), width=1)

    ix = px + panel_w - ZOOM_BOX - 8
    iy = py + panel_h - ZOOM_BOX - 8
    pil.paste(zoom, (ix, iy))

    d = ImageDraw.Draw(pil)
    # Dark header badge sitting cleanly above the pixel box
    d.rectangle([ix - 2, iy - ZOOM_HDR_H - 2, ix + ZOOM_BOX + 1, iy - 1],
                fill=(18, 22, 32), outline=(255, 205, 60), width=1)
    d.text((ix + 5, iy - ZOOM_HDR_H), f"PIXEL ZOOM x{ZOOM_SCALE} ({ZOOM_CROP}x{ZOOM_CROP})",
           fill=(255, 215, 80), font=load_font(12))
    # Crisp outer border around the pixel grid
    d.rectangle([ix - 2, iy - 2, ix + ZOOM_BOX + 1, iy + ZOOM_BOX + 1],
                outline=(255, 205, 60), width=2)


def compose(src_bgr: np.ndarray, parity: int, history_bgr: np.ndarray | None,
            masks: tuple[np.ndarray, np.ndarray], title: str,
            panel_width: int, *,
            native_ms: str = "", cbr_ms: str = "", resolve_ms: str = ""
            ) -> tuple[np.ndarray, np.ndarray]:
    """Return (canvas_bgr, cbr_out_panelres). Caller reuses cbr_out as history.

    All parity/resolve math runs at PANEL resolution (fast path); only the
    zoom-inset crop is taken from the full-resolution masked panels so
    individual pixels stay exact. History is therefore panel-res too.
    """
    sh, sw = src_bgr.shape[:2]
    pw = min(panel_width, sw)
    ph = max(1, int(round(sh * pw / sw)))
    src_p = src_bgr if pw == sw else cv2.resize(
        src_bgr, (pw, ph), interpolation=cv2.INTER_AREA)
    pmasks = parity_masks(pw, ph)
    cur_xp = pmasks[parity]
    cur_yp = pmasks[1 - parity]
    only_x_p = np.where(cur_xp[..., None], src_p, 0).astype(np.uint8)
    if history_bgr is None:
        only_y_p = np.zeros_like(src_p)
    else:
        only_y_p = np.where(cur_yp[..., None], history_bgr, 0).astype(np.uint8)
    cbr_out_p = cbr_resolve(src_p, parity, history_bgr, pmasks)

    # Full-res masked panels exist ONLY to feed the 24x24 zoom crop; build just
    # that centre slice lazily (see zoom_crop below) instead of masking 1080p.
    cur_x = masks[parity]
    cur_y = masks[1 - parity]

    half = ZOOM_CROP // 2
    cy0 = max(0, sh // 2 - half)
    cx0 = max(0, sw // 2 - half)
    sl = np.s_[cy0:cy0 + ZOOM_CROP, cx0:cx0 + ZOOM_CROP]

    hf_crop: np.ndarray | None = None
    if history_bgr is not None:
        hf = cv2.resize(history_bgr, (sw, sh), interpolation=cv2.INTER_AREA) \
            if history_bgr.shape[1] != sw else history_bgr
        hf_crop = hf[sl]

    def zoom_crop(which: str) -> np.ndarray:
        base = src_bgr[sl]
        if which == "actual":
            return base
        if which == "x":
            m = cur_x[sl]
            return np.where(m[..., None], base, 0).astype(np.uint8)
        if which == "y":
            if hf_crop is None:
                return np.zeros((ZOOM_CROP, ZOOM_CROP, 3), dtype=np.uint8)
            m = cur_y[sl]
            return np.where(m[..., None], hf_crop, 0).astype(np.uint8)
        # Faithful temporal + spatial fallback on the full-res crop
        crop_masks = (masks[0][sl], masks[1][sl])
        return cbr_resolve(base, parity, hf_crop, crop_masks)

    p1_stat = f" | Native Avg: {native_ms}" if native_ms else ""
    p4_parts = []
    if resolve_ms:
        p4_parts.append(f"Resolve: {resolve_ms}")
    if cbr_ms:
        p4_parts.append(f"CBR Avg: {cbr_ms}")
    p4_stat = f" ({' | '.join(p4_parts)})" if p4_parts else " (Temporal + Spatial Fallback)"

    panels = [
        (f"1  GROUND TRUTH (100% Shaded{p1_stat})", src_p, "actual"),
        (f"2  ACTIVE SAMPLES (Frame N -- 50% Shaded | Parity={parity})", only_x_p, "x"),
        (f"3  TEMPORAL HISTORY (Frame N-1 -- 50% Reused | Parity={1 - parity})", only_y_p, "y"),
        (f"4  CBR RECONSTRUCTED OUTPUT{p4_stat}", cbr_out_p, "cbr"),
    ]
    canvas_w, canvas_h = canvas_size(pw, ph)
    canvas = np.full((canvas_h, canvas_w, 3), (20, 14, 12), dtype=np.uint8)  # BGR dark bg
    pil = Image.fromarray(cv2.cvtColor(canvas, cv2.COLOR_BGR2RGB))
    d = ImageDraw.Draw(pil)
    d.text((PAD, 6), "Checkerboard Rendering (CBR) -- Temporal Reconstruction Pipeline",
           fill=(255, 255, 255), font=load_font(26))
    d.text((PAD, 36),
           f"{title}   |   Parity Rule: ((x ^ y) & 1) == {parity}   |   "
           "50% Active Samples + 50% Temporal History -> 100% Resolved",
           fill=(170, 180, 200), font=load_font(15))
    tw = pw + PAD
    for i, (label, panel_small, which) in enumerate(panels):
        px = PAD + (i % 2) * tw
        py = TITLE_H + PAD + (i // 2) * (LABEL_H + ph)
        d.rectangle([px, py, px + pw - 1, py + LABEL_H - 6], fill=(34, 43, 64))
        d.text((px + 8, py + 5), label, fill=(220, 230, 248), font=load_font(17))
        pil.paste(Image.fromarray(cv2.cvtColor(panel_small, cv2.COLOR_BGR2RGB)),
                  (px, py + LABEL_H))
        add_zoom_inset(pil, zoom_crop(which), px, py + LABEL_H, pw, ph)
    canvas_bgr = cv2.cvtColor(np.asarray(pil), cv2.COLOR_RGB2BGR)
    assert canvas_bgr.shape[1] == canvas_w and canvas_bgr.shape[0] == canvas_h
    return canvas_bgr, cbr_out_p


def frame_is_corrupt(bgr: np.ndarray) -> bool:
    """Opt-in guard for torn/blue-noise frames in phone recordings.

    Deliberately conservative: dark blue night skies are NOT flagged
    (requires extreme saturation dominance at high mean brightness)."""
    gray = cv2.cvtColor(bgr, cv2.COLOR_BGR2GRAY)
    mean = float(gray.mean())
    if mean < 3.0 or mean > 252.0:  # near-black / blown-out
        return True
    b_ch, g_ch, r_ch = cv2.split(bgr)
    b, g, r = float(b_ch.mean()), float(g_ch.mean()), float(r_ch.mean())
    if b > r * 2.6 and b > g * 2.0 and mean > 90:
        return True
    return False


def make_gif(ffmpeg: str, mp4_path: str, gif_path: str,
             gif_start: float, gif_duration: float) -> None:
    """2-pass palette GIF from the finished MP4 (never in-place overwrite)."""
    pal = gif_path + "._pal.png"
    vf = f"fps=10,scale=800:-1:flags=lanczos"
    subprocess.run([ffmpeg, "-y", "-ss", str(gif_start), "-i", mp4_path,
                    "-t", str(gif_duration), "-vf", f"{vf},palettegen=stats_mode=diff",
                    pal], capture_output=True)
    subprocess.run([ffmpeg, "-y", "-ss", str(gif_start), "-i", mp4_path,
                    "-t", str(gif_duration), "-i", pal,
                    "-lavfi", f"[0:v]{vf}[x];[x][1:v]paletteuse=dither=bayer:bayer_scale=4",
                    gif_path], capture_output=True)
    try:
        os.remove(pal)
    except OSError:
        pass


def process(video: str, out_prefix: str | None, preview_seconds: float | None,
            start_seconds: float = 0.0, *,
            panel_width: int = 960, gif_start: float = 0.0,
            gif_duration: float = 4.0, guard_corrupt: bool = False,
            native_ms: str = "", cbr_ms: str = "", resolve_ms: str = "") -> None:
    cap = cv2.VideoCapture(video)
    if not cap.isOpened():
        raise SystemExit(f"Cannot open video: {video}")
    fps = cap.get(cv2.CAP_PROP_FPS) or 25.0
    total = int(cap.get(cv2.CAP_PROP_FRAME_COUNT))
    src_w = int(cap.get(cv2.CAP_PROP_FRAME_WIDTH))
    src_h = int(cap.get(cv2.CAP_PROP_FRAME_HEIGHT))
    masks = parity_masks(src_w, src_h)
    if start_seconds > 0:
        cap.set(cv2.CAP_PROP_POS_MSEC, start_seconds * 1000.0)
        start_frame = cap.get(cv2.CAP_PROP_POS_FRAMES)
    else:
        start_frame = 0.0
    remaining = max(0, total - int(start_frame))

    ffmpeg = shutil.which("ffmpeg")
    ff_proc = None
    if out_prefix:
        os.makedirs(os.path.dirname(os.path.abspath(out_prefix)), exist_ok=True)
        if ffmpeg:
            pw = min(panel_width, src_w)
            ph = max(1, int(round(src_h * pw / src_w)))
            out_w, out_h = canvas_size(pw, ph)
            ff_proc = subprocess.Popen(
                [ffmpeg, "-y", "-f", "rawvideo", "-pix_fmt", "bgr24",
                 "-s", f"{out_w}x{out_h}", "-r", str(fps), "-i", "-",
                 "-c:v", "libx264", "-pix_fmt", "yuv420p", "-preset", "veryfast",
                 "-crf", "20",
                 out_prefix + ".mp4"],
                stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    max_frames = remaining if preview_seconds is None else int(fps * preview_seconds)

    history = None
    last_good = None
    idx = 0
    replaced = 0
    while idx < max_frames:
        ok, frame = cap.read()
        if not ok or frame is None:
            break  # true EOF: stop cleanly, never freeze-loop
        if guard_corrupt and frame_is_corrupt(frame) and last_good is not None:
            replaced += 1
            frame = last_good
        else:
            last_good = frame
        t = start_seconds + idx / fps
        canvas, cbr_out = compose(frame, idx & 1, history, masks,
                                  f"t={t:05.1f}s  Frame={idx}", panel_width,
                                  native_ms=native_ms, cbr_ms=cbr_ms,
                                  resolve_ms=resolve_ms)
        if ff_proc is not None:
            ff_proc.stdin.write(canvas.tobytes())
        if idx % 90 == 0:
            print(f"  frame {idx}/{max_frames}  t={t:.1f}s  replaced={replaced}")
        history = cbr_out
        idx += 1
    cap.release()
    if ff_proc is not None:
        ff_proc.stdin.close()
        ff_proc.wait()

    if out_prefix:
        if ff_proc is not None:
            make_gif(ffmpeg, out_prefix + ".mp4", out_prefix + ".gif",
                     gif_start, gif_duration)
        print(f"Wrote {out_prefix}.mp4 (+ .gif) "
              f"({idx} frames, {replaced} corrupt replaced)")
    elif preview_seconds is not None:
        print(f"Preview OK: {idx} frames processed, {replaced} corrupt replaced")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("video", help="Input gameplay video (.mp4)")
    ap.add_argument("--out", default=None,
                    help="Output prefix, e.g. docs/assets/cbr_video_demo (writes .gif + .mp4)")
    ap.add_argument("--preview", type=float, default=None, metavar="SECONDS",
                    help="Only process the next N seconds (dry-run check)")
    ap.add_argument("--start", type=float, default=0.0, metavar="SECONDS",
                    help="Start offset into the source video")
    ap.add_argument("--panel-width", type=int, default=960,
                    help="Panel width in output (default 960; zoom inset stays full-res)")
    ap.add_argument("--gif-start", type=float, default=0.0,
                    help="GIF window start in output MP4 seconds (default 0)")
    ap.add_argument("--gif-duration", type=float, default=4.0,
                    help="GIF window length in seconds (default 4.0)")
    ap.add_argument("--guard-corrupt", action="store_true",
                    help="Enable corrupt-frame replacement (off by default)")
    ap.add_argument("--native-ms", default="", help="Benchmarked native frametime, e.g. '33.3 ms'")
    ap.add_argument("--cbr-ms", default="", help="Benchmarked CBR total frametime, e.g. '25-30 ms'")
    ap.add_argument("--resolve-ms", default="", help="CBR compute resolve time, e.g. '~2.1 ms'")
    args = ap.parse_args()
    process(args.video, args.out, args.preview, args.start,
            panel_width=args.panel_width, gif_start=args.gif_start,
            gif_duration=args.gif_duration, guard_corrupt=args.guard_corrupt,
            native_ms=args.native_ms, cbr_ms=args.cbr_ms,
            resolve_ms=args.resolve_ms)


if __name__ == "__main__":
    main()
