# How it was made

The goal was plain: make a Pi 500+ play 4K film by itself, without overclocking and without patching the system. This is the order things happened in, including what failed.

## 1. The chip was there, but nothing used it

On four cores, a 4K 10-bit clip decoded at 10 to 22 frames a second with the processor about 90% busy. The kernel already had a driver for the video chip (`/dev/video19`, `rpi-hevc-dec`), but it is a *stateless* one: the program has to parse the stream and describe every picture. Ubuntu's FFmpeg cannot talk to it. It can talk to VA-API drivers, though, and VA-API hands over exactly that parsed information. So the missing piece was one library that translates VA-API into V4L2 requests.

Decoded frames were compared by checksum with other decoders. All 1,026 frames of the final check were right. Along the way FFmpeg's own decoder turned out to be the wrong one on one small clip: the checksum the encoder had written into the file agreed with the chip.

| 4K 10-bit clip | four cores | video chip |
|---|---|---|
| 61 Mbit/s | 21.7 fps | 131.8 fps |
| 128 Mbit/s | 15.1 fps | 57.8 fps |
| 428 Mbit/s | 9.9 fps | 26 fps |

## 2. Getting a real player to accept it

mpv loaded the driver and then ignored it. Three separate reasons:

1. **It asks before playing.** mpv creates an empty picture and exports it, to see if the desktop takes the layout. The driver only exported decoded pictures. Now an unused one is exported as a black picture.
2. **It chose Vulkan.** With explicit options everything worked; with a plain settings file it fell back to the processor without a visible message. A test that jumped around in a film showed `hwdec: no`, and the jumping looked guilty. It was not: the chip had never been used in that run. `gpu-api=opengl` fixed it.
3. **Its normal scaling is too heavy here.** 94 frames dropped with the default settings, none with `profile=fast`.

Result: 24 fps film went from 97 dropped frames in 7 seconds to none, and from 93% processor use to 5%. A screenshot of the 8-bit clip was identical to the processor's version; in 10 bit no dot differed by more than 1 step of 255.

## 3. Why 60 fps still lost frames

About 9% were lost. Decoding was not the cause: the chip does 130 frames a second. The kernel's own counter (`gpu_stats`) showed the *graphics* chip 97% busy. Before a picture can be drawn, Mesa unpacks the 10-bit column layout into an ordinary one at full 4K size, even if the screen is 1080p.

So the driver learned to do both in one step: read the packed words directly from memory (Vulkan can treat the picture as a plain buffer) and write only a 1080p picture. It is offered as standard VA-API video processing, so mpv uses it through its `scale_vaapi` filter.

| Version of the shader | Frames dropped in 6 s |
|---|---|
| none | 31 to 38 |
| 1. general scaling, four reads for each new dot | 15 |
| 2. exactly half size, two wider reads | 2 to 5 |
| 3. four new dots at once, using the order of bytes in the graphics chip's tiles | 1 to 5 |

One small trap: Mesa asks for 256 spare bytes after any buffer that ends exactly on a page, and the video chip's pictures do. Declaring the buffer four bytes shorter solved it.

## 4. Four wrong guesses

Version 3 took 12.4 ms for each picture inside the player and 3.6 ms in a test of its own. Each explanation got its own test:

| Guess | Test | Result |
|---|---|---|
| Too much arithmetic | versions 2 and 3 | helped less than expected, not the main reason |
| Video memory is slower to read, being one solid block instead of scattered pages | same test with a solid block (CMA) | 3.60 against 3.60 ms: wrong |
| The graphics chip slows its clock between pictures | pauses of 1 to 12 ms | 3.60 to 3.61 ms: wrong |
| The video chip takes the memory bandwidth | decode flat out at the same time | 4.05 ms: a little |

What answered it was counting the graphics time of each program separately (`/proc/PID/fdinfo`):

| Part of each frame | Time |
|---|---|
| making the picture smaller | 3.6 ms |
| mpv drawing it | 5.5 ms |
| the desktop putting it on the (hidden) screen | about 5.4 ms |

The step was quick; it was waiting for its turn. Drawing one full 1080p layer simply costs this chip about 5 ms, whatever mpv's settings. The sum is 14.5 of the 16.7 ms a frame has at 60 fps, which is why a few are still lost.

Removing one layer by giving the pictures straight to the desktop (`--vo=dmabuf-wayland`) works for 8 bit. For 10 bit, mpv refuses, because KDE's compositor does not know the packed format.

## 5. HDR

HDR at 30 fps is fine. At 60 fps, fitting the brightness onto an ordinary screen costs too much: 39 to 66% of the frames were lost. A lighter curve (`mobius`) brings that to 12 to 15%. Hard clipping was no faster than that and looks worse, so it is not used.

## 6. Mistakes worth knowing about

- **A test clip that ended too early.** Played at double speed, an 8-bit clip was over before the measurement was. It made 8-bit look three times cheaper than it is, and for a while pointed in the wrong direction.
- **Another job on the machine.** A chess engine started during one round and took half the processor. Those numbers were thrown away, and from then on its use was recorded with each run.
- **A lost connection looked like a crash.** The Pi stopped answering in the middle of the first Vulkan test. The Pi was fine; the laptop used to control it had gone to sleep. Tests now run on their own and save their results on the Pi.

## 7. What was tested in the end

- 4K60 three times 9 seconds: 14, 6 and 5 of about 540 frames dropped; later short runs: 13 of about 350, and 14 of about 300 with a freshly downloaded copy
- 12 damaged 1080p files and 6 damaged 4K60 files: no crash, no hang
- 23 jumps in 8 seconds: still on the chip, still made smaller
- a playlist that changes between H.265 and H.264, 4K and 1080p, SDR and HDR
- memory and open files steady while a clip repeats
- `make test`: seven sizes and formats against a plain calculation, 0 faults

## Still open

- a real screen, real films, and longer than half a minute
- giving the pictures directly to the display chip, which can read this layout itself and would need no graphics work at all
- HDR conversion inside the shrinking step
- Raspberry Pi OS and browsers
