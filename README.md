<div align="center">

# asciiwall

**Live ASCII wallpaper for Wayland and X11. Turns any video into coloured text and plays it on your desktop.**

<img src="assets/preview.gif" width="720" alt="A still picture catches fire and burns into live coloured ASCII text, then burns back into the picture">

<sub>Actual size: the picture burning into the live text and back (<code>--still</code>, <code>--transition 3.5</code>, see
<a href="#switching-between-a-picture-and-the-text">below</a>). Art by Ainezu, animated by RaeZ (<a href="https://www.youtube.com/watch?v=twReh1vCEFY">Silver Palace – Cinderella Live Wallpaper</a>).</sub>

</div>

This is not a video of text. `asciigrid` converts a video to a grid of characters and colours once, and
`asciiwall` draws those characters live on the GPU, pixel-sharp, on every monitor. The process uses about
2 to 4% of one CPU core on two 1080p screens. On Wayland it draws only when the compositor asks for a frame,
so a wallpaper hidden behind windows costs next to nothing.

## Install

You need a C compiler, `make`, `pkg-config` and the OpenGL headers, plus the Wayland headers (wayland-client,
wayland-egl, EGL, `wayland-scanner`, wayland-protocols), the X11 ones (X11, Xext, Xrandr), or both: `make`
builds in whatever it finds. For the converter: `ffmpeg`, `fontconfig` and Python 3 with numpy, Pillow, scipy
and scikit-image.

```sh
# Void
sudo xbps-install -S gcc make pkg-config libglvnd-devel MesaLib-devel \
    wayland-devel wayland-protocols libX11-devel libXext-devel libXrandr-devel \
    ffmpeg fontconfig python3-numpy python3-Pillow python3-scipy python3-scikit-image

# Debian / Ubuntu
sudo apt install build-essential pkg-config libgl-dev libegl-dev libopengl-dev \
    libwayland-dev wayland-protocols libx11-dev libxext-dev libxrandr-dev \
    ffmpeg fontconfig python3-numpy python3-pil python3-scipy python3-skimage
```

`make WAYLAND=0` or `make X11=0` leaves one out.

```sh
git clone https://github.com/Abiin-kun/asciiwall
cd asciiwall
make
sudo make install                    # or: make install PREFIX=~/.local
```

## Use

```sh
asciigrid video.mp4 wall.asc         # convert once
asciiwall wall.asc &                 # play it on the desktop, looping
pkill asciiwall                      # stop
```

No video at hand? Make this one:

<img src="assets/screenshot.png" width="820" alt="A Mandelbrot zoom drawn entirely with coloured ASCII characters">

```sh
ffmpeg -f lavfi -i "mandelbrot=size=1920x1080:rate=30:start_scale=1.2:end_scale=0.002:end_pts=300:maxiter=400:inner=period" \
    -t 8 -pix_fmt yuv420p demo.mp4
```

To start it at login, add `asciiwall /path/to/wall.asc &` to your `bspwmrc`, `.xinitrc` or similar, or on
Wayland to your compositor's autostart (niri: `spawn-at-startup "asciiwall" "/path/to/wall.asc"`; sway:
`exec asciiwall /path/to/wall.asc`; Hyprland: `exec-once = asciiwall /path/to/wall.asc`).

### asciigrid

| Option | |
| --- | --- |
| `--size 1920x1080` | your monitor's resolution; the video is scaled and cropped to fill it |
| `--cell 6x12` | character size in pixels; smaller means more detail |
| `--fps 30` | frames per second |
| `--frames N` | stop after N frames |
| `--font NAME` | monospace font file or fontconfig name (default Hack Bold, else your monospace font) |
| `--contrast 0.35` | local contrast, 0 to 1; brings out detail in dark scenes |
| `--lines 0` | 0 to 1: thin dark lines inside a cell darken it, so line art (eyes, outlines) is drawn, not averaged away |
| `--gamma 0.75` | tone curve; above 1 spreads bright areas over more characters |
| `--white 0.9` | brightness that gets the densest character; above 1 keeps shading in light skin and white hair |
| `--preview N out.png` | also save frame N as a picture |

Short loops work best: at the default settings a `.asc` file takes about 3.5 MB per second of video.

Bright anime art (light skin, white hair) turns into a wall of `@` at the defaults, and faces vanish. What
works: more colour first (`ffmpeg -vf eq=saturation=1.5`), then
`--cell 4x8 --contrast 0.5 --lines 0.6 --gamma 1.6 --white 1.15`.

### asciiwall

| Option | |
| --- | --- |
| `--fps N` | redraw at most N times a second |
| `--bg 0.3` | strength of the dim colour behind the characters, 0 for pure black |
| `--sock PATH` | open a control socket |
| `--wid ID` | X11: draw inside an existing window, e.g. from `xwinwrap` |
| `--tiles N` | with `--wid`, repeat the picture N times side by side |
| `--vivid S` | colour saturation, 1 = as converted |
| `--gain G` | brightness of the text, 1 = as converted |
| `--curve C` | contrast: above 1 makes bright parts brighter and dark parts darker (black and white stay put) |
| `--smooth` | blend colours between characters instead of one flat colour per cell: no blocky squares where the colour changes fast, like around eyes |
| `--still PIC.ppm` | start on this picture and burn it into the text (see below) |
| `--origin X,Y` | where the fire starts, as fractions of the screen (default `0.5,0.5`) |
| `--transition S` | seconds the fire takes to cross the screen (default 1.8) |
| `--start N` | first frame (default: with `--still`, the frame that looks most like the picture) |

The control socket takes a few of mpv's JSON commands: `pause`, `speed`, `video-zoom` and `brightness`.

### Switching between a picture and the text

Give asciiwall the picture your wallpaper program shows underneath, as a binary PPM, and switching feels
like one wallpaper changing form. It starts on that picture, drawn exactly as `swaybg -m fill` draws it,
and a fire spreads from `--origin`, scrambling the picture into characters that settle as the animation
starts moving (from the frame most like the picture). `kill -USR2` burns the text back into the picture and
exits, so the picture underneath takes over without a flash. USR2 while the first fire is still spreading
makes it draw back into the picture instead.

```sh
ffmpeg -i wall.png -pix_fmt rgb24 -c:v ppm wall.ppm
swaybg -m fill -i wall.png &
asciiwall wall.asc --still wall.ppm --origin 0.3,0.6 &
pkill -USR2 asciiwall                # back to the picture
```

```sh
asciiwall wall.asc --sock /tmp/asciiwall.sock &
echo '{"command":["set_property","pause",true]}' | socat - UNIX-CONNECT:/tmp/asciiwall.sock
```

## Notes

- Wayland: needs the wlr-layer-shell protocol (niri, sway, Hyprland, river, Wayfire, labwc and others; not
  GNOME). It makes one background surface per output, named `wallpaper`, so compositor rules for wallpapers
  apply (niri: `place-within-backdrop`). Tested on niri.
- X11: tested on bspwm. Desktops that draw their own wallpaper window may cover it.
- It uses Wayland when `WAYLAND_DISPLAY` is set and there is no `--wid`, otherwise X11.
- The picture is centred at its exact size, so convert with `--size` matching your monitor.
- The `.asc` format is described at the top of [asciigrid.py](asciigrid.py).

## License

[MIT](LICENSE)
