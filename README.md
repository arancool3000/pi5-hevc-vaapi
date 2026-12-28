# 4K H.265 video on a Raspberry Pi 5, in ordinary Ubuntu

The Raspberry Pi 5 and 500/500+ have a chip that decodes H.265 (HEVC) video, but Ubuntu's normal FFmpeg and mpv cannot use it. This is a small VA-API driver that connects them. No patched FFmpeg, no patched mpv, and no admin rights to try it.

| 4K video in mpv | Processor only | With this driver |
|---|---|---|
| 24 fps, 10-bit, 50 Mbit/s | 59% of frames dropped, processor 93% busy | **0 dropped, 5% busy** |
| 30 fps, 10-bit HDR (HLG) | 50% dropped, 93% busy | **0 dropped, 6 to 9% busy** |
| 60 fps, 10-bit, 60 Mbit/s | 64% dropped, 95% busy | **5 to 15 frames lost while starting, then 0 to 1 in 36 s, 14% busy** |
| 60 fps, 10-bit HDR | 63% dropped, 95% busy | about 12% dropped, 12% busy |

Decoding alone, without drawing, on a 61 Mbit/s 4K 10-bit clip: 132 frames a second on the chip, 22 on the four cores.

Measured in December 2026 on a Pi 500+ (16 GB, normal 2.4 GHz clock) with Ubuntu 26.04, Linux 7.0.0-1024-raspi, Mesa 26.2.4, mpv 0.41 and KDE Plasma 6.6, on a hidden 1920x1080 desktop. "Dropped" is mpv's own count: over 40 seconds at 60 fps, 24 seconds for 60 fps HDR, and 5 to 9 seconds for the others and for the processor.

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
- **the `uhd60` profile**: at 50 and 60 fps it lets the driver make the pictures half as big first. Without it 9% of the frames are lost all the time (38% with HDR).

## Where it was tested

| | Pi 500+, Ubuntu 26.04 | Pi 5, Raspberry Pi OS (bookworm) |
|---|---|---|
| Linux / Mesa / libva | 7.0.0-1024-raspi / 26.2 / 2.23 | 6.12 (rpt) / 24.2 / 2.17 |
| Decoding | yes | yes, 96 of 96 pictures the same as FFmpeg's own decoder |
| Making pictures smaller, all sizes | yes | yes |
| Playing in mpv | yes | not tried, only decoding |

On Raspberry Pi OS with FFmpeg 5.1 add `-threads 1`: with more threads that version stops with an error of its own (`stash_hwaccel`).

## What it does not do

**Because the chip cannot:**

- Only H.265, 8 and 10 bit 4:2:0, up to 4096x4096. There is nothing in the Pi 5 for VP9, AV1 or H.264, so **YouTube gets no faster**.
- More than about 370 Mbit/s at 4K: a 428 Mbit/s, 30 fps clip ran at 26.
- 4K at 60 fps on a 4K screen. Drawing one full 1080p layer takes the graphics chip about 5 ms, and a 4K layer is four times that.

**Because browsers do not let it:**

- **Firefox 162**: its sandbox keeps the driver file and the video device out of reach. With the sandbox off for a test, the driver loaded, but Firefox still kept hardware decoding switched off. Do not switch the sandbox off for this.
- **Chromium 156** (Raspberry Pi's package, on Ubuntu): says it cannot play H.265 at all.

**Not known yet:**

- Nobody has watched it on a real screen. All playing was measured on a hidden 1920x1080 desktop. There it ran for 10 minutes, repeating two clips, with steady memory (under 5 MB more), always on the chip, at 43 °C at most.
- Films from discs or phones. The clips were a [camera shot of the Ultra Video Group](https://ultravideo.fi/), versions of it, and pictures made by a computer.

## Safety

A video file is untrusted data, so the driver was attacked on purpose. [tests/fuzz.c](tests/fuzz.c) damages real clips at random and then uses the pictures in every way the driver offers, while the compiler's address checker watches each memory access. About 1,900 rounds with 12 clips and 31,000 pictures, the last 360 rounds with the published code, gave no memory error and no hang.

Reading the code first had found two real holes, both fixed: a slice with nothing after its header was given to the kernel with a length of 4 billion bits, and a picture size above 4096 was not refused. The attack then found that closing the chip in the middle of a picture upsets the kernel; the driver now waits.

That is a serious test, not a guarantee. The kernel's own driver is outside of it. Only damaged *files* were tried, not a program that calls the driver with bad intentions.

## How it works

1. **[src/rpihevc_drv_video.c](src/rpihevc_drv_video.c)** takes the already parsed stream from FFmpeg (VA-API) and hands it to the kernel's `rpi-hevc-dec` driver (V4L2 stateless requests). Finished pictures stay where the chip wrote them and are passed on without copying.
2. **[src/shrink.c](src/shrink.c)** is VA-API "video processing" with Vulkan: it reads the chip's column layout (SAND128, three 10-bit samples in 32 bits) straight from memory and writes a smaller NV12 or P010 picture. 4K to 1080p takes 3.6 ms.

`make test` (needs `libegl-dev libgles-dev libgbm-dev`) checks the second part dot by dot against a plain calculation and times it. For 4K 10-bit to 1080p every value is exact. `make fuzz CLIP=some.mkv` (needs `libavformat-dev`) attacks the driver.

| Variable | |
|---|---|
| `RPIHEVC_QUIET=1` | no messages |
| `RPIHEVC_STATS=1` | how many pictures were made smaller, and how long each took |
| `RPIHEVC_PLAIN=1` | names the layout the way Mesa announces it, for `--vo=dmabuf-wayland` (8 bit only on KDE) |
| `RPIHEVC_OLD_BITS=1` or `0` | how the length of a slice is counted. Kernels disagree; the driver finds out by itself with the first picture, which can leave one line in the kernel log |

**[How it was made](docs/PROCESS.md)**: every step, including the guesses that were wrong.

## Thanks

To the people behind the kernel's HEVC driver, Mesa, FFmpeg, mpv and GStreamer. Their code and documentation showed how the pieces fit; no code was copied from them. Written with the help of Claude (Anthropic). MIT licence.
