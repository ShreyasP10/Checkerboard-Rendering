#!/usr/bin/env python3
"""Interactive pixel-by-pixel checkerboard rendering demo (no GPU required).

Shows the exact parity rule used by this project on a tiny synthetic scene:

  * Odd frame: pixels with (x XOR y) == 1 are freshly rendered (white),
    the other half is dark holes filled from the previous frame's history.
  * Even frame: the white/dark sets swap.

Controls / buttons animate frames, zoom the pixel grid, and toggle a
"current samples" mask overlay.  Run:

    python scripts/checkerboard_pixel_demo.py

Use --export-only to render the README assets without opening a window.
"""

from __future__ import annotations

import argparse
import math
import os
from typing import Tuple

import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASSETS = os.path.join(ROOT, "docs", "assets")
W, H = 64, 36          # target-resolution pixels in the synthetic scene
CELL = 12              # interpolated pixel size in image exports
MASK_COLOR = (255, 255, 255)
HOLE_COLOR = (22, 24, 30)


def scene(t: float) -> np.ndarray:
    """A tiny moving test scene in linear-ish RGB (0..255)."""
    y, x = np.mgrid[0:H, 0:W].astype(float)
    img = np.empty((H, W, 3), dtype=float)
    grad = 0.25 + 0.75 * (x / max(W - 1, 1))
    img[..., 0] = 30 + 170 * grad
    img[..., 1] = 70 + 90 * (y / max(H - 1, 1))
    img[..., 2] = 180 - 80 * grad

    # moving sun disc
    cx = 14 + 34 * (0.5 + 0.5 * math.sin(t * 0.8))
    cy = 11 + 4 * math.sin(t * 1.7)
    sun = (x - cx) ** 2 + (y - cy) ** 2 < 36
    img[sun] = (255, 215, 110)

    # diagonal fence / ground stripes
    stripe = ((x + y * 0.7) % 11) < 1.5
    img[stripe & (y > 22)] = (235, 235, 235)
    img[y > 27] = img[y > 27] * 0.55 + np.array([25, 35, 12])

    # thin diagonal edge: hard to reconstruct, makes holes obvious
    edge = np.abs((x - y * 1.7) - (18 + 6 * math.sin(t * 0.6))) < 1.2
    img[edge] = (255, 90, 60)
    return np.clip(img, 0, 255)


def active_mask(parity: int) -> np.ndarray:
    y, x = np.mgrid[0:H, 0:W]
    return ((x ^ y) & 1) == parity


def spatial_fill(target: np.ndarray, mask: np.ndarray) -> np.ndarray:
    """Fill inactive pixels from their 4 cardinal neighbours (assumed active)."""
    filled = target.copy()
    up = np.empty_like(target); up[1:] = target[:-1]; up[0] = target[0]
    down = np.empty_like(target); down[:-1] = target[1:]; down[-1] = target[-1]
    left = np.empty_like(target); left[:, 1:] = target[:, :-1]; left[:, 0] = target[:, 0]
    right = np.empty_like(target); right[:, :-1] = target[:, 1:]; right[:, -1] = target[:, -1]
    filled[~mask] = ((up + down + left + right) * 0.25)[~mask]
    return filled


def reconstruct(target: np.ndarray, parity: int, history: np.ndarray | None) -> np.ndarray:
    """Toy temporal resolve: current samples + previous-frame history.

    Frame 0 has no history, so holes are filled spatially from cardinal
    neighbours instead of leaking the unshaded ground truth.
    """
    mask = active_mask(parity)
    out = target.copy()
    if history is not None:
        out[~mask] = history[~mask]
    else:
        out = spatial_fill(target, mask)
    return np.clip(out, 0, 255)


def load_font(size: int) -> ImageFont.ImageFont:
    for name in ("arial.ttf", "segoeui.ttf", "DejaVuSans.ttf"):
        try:
            return ImageFont.truetype(name, size)
        except OSError:
            continue
    return ImageFont.load_default()


def mask_panel(parity: int, history: np.ndarray | None) -> Image.Image:
    """One panel: white = rendered this frame, dark = hole (filled from history)."""
    mask = active_mask(parity)
    panel = np.tile(np.array(HOLE_COLOR, dtype=float), (H, W, 1))
    panel[mask] = MASK_COLOR
    img = Image.fromarray(panel.astype(np.uint8)).resize(
        (W * CELL, H * CELL), Image.NEAREST)
    d = ImageDraw.Draw(img)
    for yy in range(H + 1):
        d.line([(0, yy * CELL), (img.width, yy * CELL)], fill=(60, 66, 80), width=1)
    for xx in range(W + 1):
        d.line([(xx * CELL, 0), (xx * CELL, img.height)], fill=(60, 66, 80), width=1)
    return img


def color_panel(arr: np.ndarray) -> Image.Image:
    img = Image.fromarray(arr.astype(np.uint8)).resize((W * CELL, H * CELL), Image.NEAREST)
    d = ImageDraw.Draw(img)
    for yy in range(H + 1):
        d.line([(0, yy * CELL), (img.width, yy * CELL)], fill=(0, 0, 0), width=1)
    for xx in range(W + 1):
        d.line([(xx * CELL, 0), (xx * CELL, img.height)], fill=(0, 0, 0), width=1)
    return img


def history_panel(history: np.ndarray | None) -> Image.Image:
    if history is None:
        history = np.zeros((H, W, 3), dtype=float)
    return color_panel(np.clip(history, 0, 255))


def composite(frame: int, parity: int, history: np.ndarray | None) -> Image.Image:
    target = scene(frame * 0.12)
    current = reconstruct(target, parity, history)
    panels = [
        ("TARGET (full res)", color_panel(target)),
        (f"FRAME {frame} parity={parity}: WHITE=current", mask_panel(parity, history)),
        ("HISTORY (previous frame)", history_panel(history)),
        ("RECONSTRUCTED output", color_panel(current)),
    ]
    title_h, label_h, pad = 64, 30, 14
    pw, ph = panels[0][1].size
    img = Image.new("RGB", (pad + pw * 2 + pad,
                            title_h + (label_h + ph + pad) * 2),
                    (12, 14, 20))
    d = ImageDraw.Draw(img)
    title = load_font(24)
    sub = load_font(14)
    d.text((pad, 10), "Checkerboard rendering — pixel by pixel", fill=(255, 255, 255), font=title)
    d.text((pad, 40),
           "White = shaded this frame   Dark = hole (from history)   Rule: (x XOR y) & 1 == parity",
           fill=(170, 180, 200), font=sub)
    for k, (label, panel) in enumerate(panels):
        px = pad + (k % 2) * (pw + pad)
        py = title_h + (k // 2) * (label_h + ph + pad)
        d.text((px, py), label, fill=(210, 220, 240), font=load_font(17))
        img.paste(panel, (px, py + label_h))
    return img


def export_assets() -> Tuple[str, str]:
    os.makedirs(ASSETS, exist_ok=True)
    frames = []
    history = None
    images = []
    for frame in range(6):
        parity = frame & 1
        images.append(composite(frame, parity, history))
        history = reconstruct(scene(frame * 0.12), parity, history)
    png_path = os.path.join(ASSETS, "checkerboard_pixel_demo.png")
    gif_path = os.path.join(ASSETS, "checkerboard_pixel_demo.gif")
    images[2].save(png_path)
    images[0].save(gif_path, save_all=True, append_images=images[1:],
                   duration=900, loop=0, optimize=False)
    return png_path, gif_path


def run_gui() -> None:
    import tkinter as tk
    from PIL import ImageTk

    root = tk.Tk()
    root.title("Checkerboard rendering — pixel by pixel (white = current, dark = history hole)")
    root.configure(bg="#0c0e14")

    state = {"frame": 0, "history": None, "after": None}
    labels = {}
    photos = {}

    header = tk.Label(root, bg="#0c0e14", fg="#ffffff",
                      font=("Segoe UI", 16, "bold"),
                      text="Checkerboard rendering — pixel by pixel")
    header.pack(padx=12, pady=(10, 2))
    sub = tk.Label(root, bg="#0c0e14", fg="#aab4c8", font=("Segoe UI", 10),
                   text="White pixels are shaded this frame. Dark pixels are holes filled "
                        "from the previous frame (temporal history). "
                        "60 FPS output, half the pixels shaded per frame.")
    sub.pack(padx=12, pady=(0, 8))

    grid = tk.Frame(root, bg="#0c0e14")
    grid.pack(padx=12)
    names = ["TARGET", "CURRENT FRAME MASK", "HISTORY", "RECONSTRUCTED"]
    for i, name in enumerate(names):
        r, c = (i // 2) * 2, i % 2
        lab = tk.Label(grid, bg="#0c0e14", fg="#d2dcf0", font=("Segoe UI", 10, "bold"),
                       text=name)
        lab.grid(row=r, column=c, padx=6, pady=(8, 4))
        labels[name] = lab
        cell = tk.Label(grid, bg="#0c0e14", borderwidth=0)
        cell.grid(row=r + 1, column=c, padx=6)
        photos[name] = cell

    status = tk.Label(root, bg="#0c0e14", fg="#ffd166", font=("Segoe UI", 11, "bold"))
    status.pack(pady=(8, 2))

    info = tk.Label(root, bg="#0c0e14", fg="#aab4c8", font=("Segoe UI", 10),
                    text="")
    info.pack(padx=12, pady=(0, 8))

    step = 10
    small_cell = 10

    def render(scale: int) -> None:
        frame = state["frame"]
        parity = frame & 1
        cur = scene(frame * 0.12)
        rec = reconstruct(cur, parity, state["history"])
        hand = [
            ("TARGET", color_panel(cur)),
            ("CURRENT FRAME MASK", mask_panel(parity, state["history"])),
            ("HISTORY", history_panel(state["history"])),
            ("RECONSTRUCTED", color_panel(rec)),
        ]
        for name, panel in hand:
            if scale != CELL:
                panel = panel.resize((panel.width * scale // CELL,
                                      panel.height * scale // CELL), Image.NEAREST)
            photo = ImageTk.PhotoImage(panel)
            photos[name].configure(image=photo)
            photos[name].image = photo
        active = int(active_mask(parity).sum())
        status.configure(text=f"Frame {frame}  •  parity = {parity}  •  "
                              f"white/current = {active} px  •  dark/history = {W * H - active} px")
        info.configure(text="Active pixel rule:  ((x XOR y) & 1) == frame parity   |   "
                            "Next frame flips parity, so every pixel is refreshed every 2 frames.")

    def advance() -> None:
        frame = state["frame"]
        state["history"] = reconstruct(scene(frame * 0.12), frame & 1, state["history"])
        state["frame"] += 1
        render(step)

    def play_pause():
        if state["after"] is not None:
            root.after_cancel(state["after"])
            state["after"] = None
            play_btn.configure(text="▶ Play")
        else:
            play_btn.configure(text="⏸ Pause")

            def tick():
                advance()
                state["after"] = root.after(700, tick)
            state["after"] = root.after(50, tick)

    def toggle_zoom():
        nonlocal step
        step = small_cell if step == CELL else CELL
        render(step)

    def reset():
        state["frame"] = 0
        state["history"] = None
        render(step)

    controls = tk.Frame(root, bg="#0c0e14")
    controls.pack(pady=(0, 12))
    play_btn = tk.Button(controls, text="▶ Play", command=play_pause, width=14)
    next_btn = tk.Button(controls, text="Next frame ➜", command=advance, width=14)
    zoom_btn = tk.Button(controls, text="Toggle zoom", command=toggle_zoom, width=14)
    reset_btn = tk.Button(controls, text="Reset", command=reset, width=10)
    for b in (play_btn, next_btn, zoom_btn, reset_btn):
        b.pack(side="left", padx=6, pady=4)

    render(step)
    root.mainloop()


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--export-only", action="store_true",
                    help="Render README PNG/GIF assets and exit (no window)")
    args = ap.parse_args()
    if args.export_only:
        png, gif = export_assets()
        print(f"Wrote {png}")
        print(f"Wrote {gif}")
    else:
        run_gui()


if __name__ == "__main__":
    main()
