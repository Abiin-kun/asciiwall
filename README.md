<div align="center">

# asciiwall

**Live ASCII wallpaper for X11. Turns any video into coloured text and plays it on your desktop.**

<img src="assets/screenshot.png" width="820" alt="A Mandelbrot zoom drawn entirely with coloured ASCII characters">

</div>

This is not a video of text. `asciigrid` converts a video to a grid of characters and colours once, and
`asciiwall` draws those characters live on the GPU, pixel-sharp, on every monitor. The process uses about
2% of one CPU core on two 1080p screens.

## Install

You need a C compiler, `make`, `pkg-config`, the X11, Xext, Xrandr and OpenGL headers, and for the converter
`ffmpeg`, `fontconfig` and Python 3 with numpy, Pillow, scipy and scikit-image.

```sh
# Void
sudo xbps-install -S gcc make pkg-config libX11-devel libXext-devel libXrandr-devel libglvnd-devel MesaLib-devel \
    ffmpeg fontconfig python3-numpy python3-Pillow python3-scipy python3-scikit-image

# Debian / Ubuntu
sudo apt install build-essential pkg-config libx11-dev libxext-dev libxrandr-dev libgl-dev \
    ffmpeg fontconfig python3-numpy python3-pil python3-scipy python3-skimage
```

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

No video at hand? Make the one in the screenshot:

```sh
ffmpeg -f lavfi -i "mandelbrot=size=1920x1080:rate=30:start_scale=1.2:end_scale=0.002:end_pts=300:maxiter=400:inner=period" \
    -t 8 -pix_fmt yuv420p demo.mp4
```

To start it at login, add `asciiwall /path/to/wall.asc &` to your `bspwmrc`, `.xinitrc` or similar.

### asciigrid

| Option | |
| --- | --- |
| `--size 1920x1080` | your monitor's resolution; the video is scaled and cropped to fill it |
| `--cell 6x12` | character size in pixels; smaller means more detail |
| `--fps 30` | frames per second |
| `--frames N` | stop after N frames |
| `--font NAME` | monospace font file or fontconfig name (default Hack Bold, else your monospace font) |
| `--contrast 0.35` | local contrast, 0 to 1; brings out detail in dark scenes |
| `--preview N out.png` | also save frame N as a picture |

Short loops work best: at the default settings a `.asc` file takes about 3.5 MB per second of video.

### asciiwall

| Option | |
| --- | --- |
| `--fps N` | redraw at most N times a second |
| `--bg 0.3` | strength of the dim colour behind the characters, 0 for pure black |
| `--sock PATH` | open a control socket |
| `--wid ID` | draw inside an existing window, e.g. from `xwinwrap` |
| `--tiles N` | with `--wid`, repeat the picture N times side by side |

The control socket takes a few of mpv's JSON commands: `pause`, `speed`, `video-zoom` and `brightness`.

```sh
asciiwall wall.asc --sock /tmp/asciiwall.sock &
echo '{"command":["set_property","pause",true]}' | socat - UNIX-CONNECT:/tmp/asciiwall.sock
```

## Notes

- X11 only. Tested on bspwm. Desktops that draw their own wallpaper window may cover it.
- The picture is centred at its exact size, so convert with `--size` matching your monitor.
- The `.asc` format is described at the top of [asciigrid.py](asciigrid.py).

## License

[MIT](LICENSE)
