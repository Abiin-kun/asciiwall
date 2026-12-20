#!/usr/bin/env python3
"""Turn a video into a live-ASCII wallpaper (.asc) for asciiwall, which draws it as text on the GPU.

Per cell: tone (local contrast + light sharpening) picks a character by its ink coverage in the font
at the cell size. asciiwall colours it with the cell's hue (brighter for denser characters) over a dim
copy of the cell colour. Tiny tone changes are ignored so characters don't flicker.

.asc v3 (little endian):
  "ASCW" u16 version=3, cols, rows, frames, fps, cell_w, cell_h, nglyphs
  nglyphs bytes      foreground brightness per glyph (0..255)
  nglyphs*cw*ch      glyph atlas: glyph i is the cw x ch alpha bitmap at x = i*cw (row-major, width nglyphs*cw)
  frames*rows*cols*4 cells: r g b (cell colour), glyph index
"""
import argparse
import os
import struct
import subprocess
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont
from scipy.ndimage import gaussian_filter
from skimage import exposure

MAX_FRAMES = 65535                                   # the header stores the count in 16 bits


def pair(text):
    try:
        w, h = (int(v) for v in text.lower().split("x"))
    except ValueError:
        raise argparse.ArgumentTypeError(f"expected WxH, got {text!r}")
    if not (0 < w < 65536 and 0 < h < 65536):
        raise argparse.ArgumentTypeError(f"out of range: {text!r}")
    return w, h


ap = argparse.ArgumentParser(description="Turn a video into a live-ASCII wallpaper for asciiwall.")
ap.add_argument("src", help="any video ffmpeg can read")
ap.add_argument("out", help="the .asc file to write")
ap.add_argument("--size", type=pair, default=(1920, 1080), metavar="WxH",
                help="monitor size in pixels; the video is scaled and cropped to fill it (default 1920x1080)")
ap.add_argument("--cell", type=pair, default=(6, 12), metavar="WxH",
                help="character size in pixels, smaller = more detail (default 6x12)")
ap.add_argument("--fps", type=int, default=30, help="frames per second (default 30)")
ap.add_argument("--frames", type=int, help="stop after this many frames (default: the whole video)")
ap.add_argument("--font", default="Hack,monospace:bold",
                help="monospace font: a file or a fontconfig name (default: Hack Bold, else your monospace)")
ap.add_argument("--contrast", type=float, default=0.35,
                help="share of local contrast, 0..1; brings out faces in dark scenes (default 0.35)")
ap.add_argument("--lines", type=float, default=0.0,
                help="0..1: thin dark lines inside a cell darken it, so line art (eyes, outlines) is drawn "
                     "instead of averaged away; good for anime (default 0)")
ap.add_argument("--gamma", type=float, default=0.75,
                help="tone curve; above 1 spreads bright areas over more characters, for bright faces and "
                     "white hair that would otherwise all become @ (default 0.75)")
ap.add_argument("--white", type=float, default=0.9,
                help="brightness that gets the densest character; raise it above 1 for bright scenes, so "
                     "light skin and white hair keep their shading (default 0.9)")
ap.add_argument("--preview", nargs=2, metavar=("FRAME", "PNG"),
                help="also save this frame as a PNG, drawn the way asciiwall draws it")
ap.add_argument("--bg", type=float, default=0.3,
                help="background strength in the preview, like asciiwall --bg (default 0.3)")
a = ap.parse_args()

(W, H), (CW, CH), FPS = a.size, a.cell, a.fps
COLS, ROWS = W // CW, H // CH
if not COLS or not ROWS:
    sys.exit("asciigrid: --cell is bigger than --size")
if not 0 <= a.lines <= 1 or not a.gamma > 0 or not a.white > 0.1:
    sys.exit("asciigrid: --lines must be 0..1, --gamma above 0 and --white above 0.1")
if not 0 < FPS < 65536:
    sys.exit("asciigrid: --fps is out of range")
limit = MAX_FRAMES if a.frames is None else a.frames
if not 0 < limit <= MAX_FRAMES:
    sys.exit(f"asciigrid: --frames must be 1..{MAX_FRAMES}")

# ---- glyphs: the font sized to the cell, ranked by ink coverage ----
font_file, font_index = a.font, 0
if not os.path.isfile(font_file):
    font_file, font_index = subprocess.run(["fc-match", "-f", "%{file}\n%{index}", a.font], check=True,
                                           capture_output=True, text=True).stdout.split("\n")
size = max(CH * 2, 6)
while True:
    font = ImageFont.truetype(font_file, size, index=int(font_index))
    asc, desc = font.getmetrics()
    if size <= 4 or (font.getlength("M") <= CW + 0.25 and asc + desc <= CH + 1):
        break
    size -= 1
y0 = (CH - (asc + desc)) // 2


def bitmap(ch):
    im = Image.new("L", (CW, CH), 0)
    ImageDraw.Draw(im).text((0, y0), ch, fill=255, font=font)
    return np.asarray(im, np.uint8)


CHARS = [chr(c) for c in range(32, 127) if chr(c) not in "_`'\"[]{}()<>\\/|"]   # smooth fills only
bms = np.stack([bitmap(c) for c in CHARS])
cov = bms.reshape(len(CHARS), -1).mean(1) / 255
order = np.argsort(cov, kind="stable")
# drop near-duplicate coverage levels: keeps the ramp evenly spaced and the atlas small
keep, last = [], -1
for i in order:
    if cov[i] - last > 0.004 or not keep:
        keep.append(i)
        last = cov[i]
if len(keep) < 2:
    sys.exit(f"asciigrid: {font_file} draws nothing at {CW}x{CH}, try a bigger --cell")
glyphs = bms[keep]                                   # (N, CH, CW), glyph 0 = space
lev = cov[keep] / cov[keep].max()
cuts = (lev[1:] + lev[:-1]) / 2
fgk = np.round((0.4 + 0.6 * np.sqrt(lev)) * 255).astype(np.uint8)   # foreground brightness per glyph
NG = len(keep)
atlas = glyphs.transpose(1, 0, 2).reshape(CH, NG * CW)
Y = np.array([0.2126, 0.7152, 0.0722], np.float32)


def save_preview(cell, path):                        # same maths as asciiwall's shader
    col = cell[..., :3].astype(np.float32) / 255
    gi = cell[..., 3].astype(int)
    hue = col / np.maximum(col.max(-1, keepdims=True), 1e-3)
    fg = hue * (fgk[gi] / 255)[..., None]
    bg = col * a.bg
    ink = glyphs[gi].astype(np.float32) / 255        # (ROWS, COLS, CH, CW)
    img = bg[:, :, None, None] * (1 - ink[..., None]) + fg[:, :, None, None] * ink[..., None]
    img = img.transpose(0, 2, 1, 3, 4).reshape(GH, GW, 3)
    canvas = np.zeros((H, W, 3), np.float32)
    canvas[(H - GH) // 2:(H - GH) // 2 + GH, (W - GW) // 2:(W - GW) // 2 + GW] = img
    Image.fromarray((np.clip(canvas, 0, 1) * 255 + 0.5).astype(np.uint8)).save(path)


# ---- frames: written as they are made, so long videos don't fill the memory ----
GW, GH = COLS * CW, ROWS * CH
VF = (f"fps={FPS},scale={W}:{H}:force_original_aspect_ratio=increase:flags=area,"
      f"crop={W}:{H},crop={GW}:{GH}:{(W - GW) // 2}:{(H - GH) // 2}:exact=1")
part = a.out + ".part"
n = 0


def header():
    return struct.pack("<4s8H", b"ASCW", 3, COLS, ROWS, n, FPS, CW, CH, NG)


try:
    proc = subprocess.Popen(["ffmpeg", "-v", "error", "-nostdin", "-i", a.src, "-map", "0:v:0", "-vf", VF,
                             "-frames:v", str(limit), "-f", "rawvideo", "-pix_fmt", "rgb24", "-"],
                            stdout=subprocess.PIPE)
    fb = GW * GH * 3
    prev_t = prev_c = None
    with open(part, "wb") as fo:
        fo.write(header())
        fo.write(fgk.tobytes())
        fo.write(atlas.tobytes())
        while len(buf := proc.stdout.read(fb)) == fb:
            f = np.frombuffer(buf, np.uint8).reshape(ROWS, CH, COLS, CW, 3).astype(np.float32) / 255
            c = f.mean(axis=(1, 3))                                     # cell colour (ROWS, COLS, 3)
            lum = c @ Y
            if a.lines > 0:                                             # the darker pixels of each cell
                pl = (f @ Y).transpose(0, 2, 1, 3).reshape(ROWS, COLS, CH * CW)
                k = max(CH * CW // 5, 1)
                dark = np.partition(pl, k, axis=-1)[..., :k].mean(-1)
                lum = lum - a.lines * (lum - dark)
            eq = exposure.equalize_adapthist(np.clip(lum, 0, 1), clip_limit=0.015,
                                             kernel_size=(max(ROWS // 4, 1), max(COLS // 8, 1)))
            t = a.contrast * eq + (1 - a.contrast) * lum
            t = np.clip(t + 0.7 * (t - gaussian_filter(t, 1.0)), 0, 1)  # crisper outlines
            t = np.clip((t - 0.05) / (a.white - 0.05), 0, 1) ** a.gamma
            if prev_t is not None:                                      # ignore tiny changes: no flicker
                t = np.where(np.abs(t - prev_t) < 0.03, prev_t, t)
                c = np.where((np.abs(c - prev_c).max(-1) < 0.02)[..., None], prev_c, c)
            prev_t, prev_c = t, c
            cell = np.empty((ROWS, COLS, 4), np.uint8)
            cell[..., :3] = np.round(np.clip(c, 0, 1) * 255)
            cell[..., 3] = np.searchsorted(cuts, t)
            fo.write(cell.tobytes())
            if a.preview and n == int(a.preview[0]):
                save_preview(cell, a.preview[1])
            n += 1
            if sys.stderr.isatty():
                print(f"\rframe {n}", end="", file=sys.stderr, flush=True)
        fo.seek(0)
        fo.write(header())                                              # now with the real frame count
    if sys.stderr.isatty():
        print("\r", end="", file=sys.stderr)
    if proc.wait() != 0 or n == 0:
        sys.exit(f"asciigrid: ffmpeg could not read {a.src}")
    os.replace(part, a.out)
finally:
    if os.path.exists(part):
        os.remove(part)

print(f"{a.out}: {n} frames, {COLS}x{ROWS} cells of {CW}x{CH} px, {os.path.basename(font_file)} {size}px, "
      f"{NG} glyphs: " + "".join(CHARS[i] for i in keep))
if a.preview and int(a.preview[0]) >= n:
    sys.exit(f"asciigrid: no preview, the video only has {n} frames")
