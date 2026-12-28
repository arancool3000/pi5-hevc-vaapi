# 4K H.265 video on a Raspberry Pi 5, in ordinary Ubuntu

The Raspberry Pi 5 and 500/500+ have a chip that decodes H.265 (HEVC) video, but Ubuntu's normal FFmpeg and mpv cannot use it. This is a small VA-API driver that connects them. No patched FFmpeg, no patched mpv, and no admin rights to try it.

| 4K video in mpv | Processor only | With this driver |
|---|---|---|
| 24 fps, 10-bit, 50 Mbit/s | 58% of frames dropped, processor 93% busy | **0 dropped, 5% busy** |
| 30 fps, 10-bit HDR (HLG) | 50% dropped, 93% busy | **0 dropped, 6 to 9% busy** |
| 60 fps, 10-bit, 60 Mbit/s | 64% dropped, 95% busy | **1 to 4% dropped, 14% busy** |
| 60 fps, 10-bit HDR | 63% dropped, 95% busy | 12 to 15% dropped, 12% busy |

Decoding alone, without drawing, on a 61 Mbit/s 4K 10-bit clip: 132 frames a second on the chip, 22 on the four cores.

Measured in December 2026 on a Pi 500+ (16 GB, normal 2.4 GHz clock) with Ubuntu 26.04, Linux 7.0.0-1024-raspi, Mesa 26.2.4, mpv 0.41 and KDE Plasma 6.6, on a hidden 1920x1080 desktop. "Dropped" is mpv's own count over 5 to 9 seconds of film.

## Try it

```sh
sudo apt install build-essential libva-dev libvulkan-dev mpv
git clone https://github.com/arancool3000/pi5-hevc-vaapi && cd pi5-hevc-vaapi
make
LIBVA_DRIVERS_PATH=$PWD LIBVA_DRIVER_NAME=rpihevc mpv --config-dir=$PWD film.mkv
```

Press `i` in mpv: the decoder line should mention `vaapi`. Only programs started with those two variables see the driver, so nothing else changes. Your user needs access to `/dev/video*` and `/dev/dri/*` (being logged in at the desktop is normally enough, otherwise the groups `video` and `render`).

To keep it, copy the lines of [mpv.conf](mpv.conf) to `~/.config/mpv/mpv.conf` and start mpv with the two variables set. Three of them matter:

- **`gpu-api=opengl`**: left alone, mpv chooses Vulkan here, cannot take the chip's pictures, and silently goes back to the processor.
- **`profile=fast`**: with mpv's normal settings the same 24 fps film dropped 94 frames in 7 seconds.
- **the `uhd60` profile**: at 50 and 60 fps it lets the driver make the pictures half as big first. Without it about 9% of the frames are lost.

## What it does not do

- Only H.265, 8 and 10 bit 4:2:0, up to 4096x4096. The chip has nothing for VP9, AV1 or H.264, so **YouTube gets no faster**.
- Firefox and Chromium were not tried. Their video processes are sandboxed and probably cannot reach the chip.
- More than about 370 Mbit/s at 4K is too much for the chip: a 428 Mbit/s, 30 fps clip ran at 26.
- 4K at 60 fps on a 4K screen is too slow, because unpacking 10-bit pictures at full size keeps the graphics chip busy for most of each frame.
- It has not been watched on a real screen yet, and it was not tested on Raspberry Pi OS, on other Pi 5 models, or with real films. All clips were made for the test or come from the [Ultra Video Group](https://ultravideo.fi/).
- It survived a few dozen damaged files, but nobody has checked it properly for security. Be careful with files from strangers.
- Copying made-smaller pictures back to normal memory (`hwdownload`) is not supported.

If every picture fails on another kernel, try `RPIHEVC_OLD_BITS=1`: kernels disagree on how the length of a slice is counted.

## How it works

1. **[src/rpihevc_drv_video.c](src/rpihevc_drv_video.c)** takes the already parsed stream from FFmpeg (VA-API) and hands it to the kernel's `rpi-hevc-dec` driver (V4L2 stateless requests). Finished pictures stay where the chip wrote them and are passed on without copying.
2. **[src/shrink.c](src/shrink.c)** is VA-API "video processing" with Vulkan: it reads the chip's column layout (SAND128, three 10-bit samples in 32 bits) straight from memory and writes a smaller NV12 or P010 picture. 4K to 1080p takes 3.6 ms.

`make test` (needs `libegl-dev libgles-dev libgbm-dev`) checks the second part dot by dot against a plain calculation and times it. For 4K 10-bit to 1080p every value is exact.

| Variable | |
|---|---|
| `RPIHEVC_QUIET=1` | no messages |
| `RPIHEVC_STATS=1` | how many pictures were made smaller, and how long each took |
| `RPIHEVC_PLAIN=1` | names the layout the way Mesa announces it, for `--vo=dmabuf-wayland` (8 bit only on KDE) |
| `RPIHEVC_OLD_BITS=1` | see above |

**[How it was made](docs/PROCESS.md)**: every step, including the guesses that were wrong.

## Thanks

To the people behind the kernel's HEVC driver, Mesa, FFmpeg, mpv and GStreamer. Their code and documentation showed how the pieces fit; no code was copied from them. Written with the help of Claude (Anthropic). MIT licence.
