# Android: frame rate on the phone, scene by scene

Goal (owner, 2026-12-23): at least 60 fps locked on the Galaxy Z Fold 7, 120 as an extra goal.

**What counts as locked 60:** in a played fight of at least 2 minutes, after 10+ minutes of play so the phone is warm:
average 59.5+, worst 5 s 58+, under 1 % of frames later than 20 ms, right game speed, picture checked in screenshots.

**How it is measured:** `scripts/android/phone_run.py` teleports to a checkpoint (the debug chapter start, from its own
debug save), plays the fight with the game's own command script, and records the fps lines, the share of late frames,
the renderer's per-frame times, GPU load and clock (kgsl), temperatures, thermal status and per-thread CPU time.
Results are kept in `build/android/perf/` (not in the repository).

Columns: fps average / worst 5 s; frame time p50 and p99 in ms; late = frames over 20 ms; GPU = kgsl load and clock;
GPU thread = the renderer thread's ms a frame (draws / dispatches / present); heat = thermal status and skin
temperature at the end.

## Baseline, 2026-12-23

Build 709a58b (Vulkan stage 2693fbc). Cover screen 2520x1080, game at 1920x1080 (docked mode), no render scale.
3 minutes played before 2 measured minutes: the phone is at thermal status 2-3 by then, not yet fully warm.

| Scene | fps avg / worst | p50 / p99 ms | late | GPU | GPU thread ms | heat |
|---|---|---|---|---|---|---|
| ch 2 1:5 ST020 | 15.3 / 11.2 | 62 / 117 | 99.6 % | 66 % at 707 MHz | 16.5 / 42.3 / 4.9 | 3, 43.1 C |
| ch 1 0:1 ST010 | 30.7 / 8.1 | 42 / 94 | 79.8 % | 81 % at 625 MHz | 13.3 / 26.6 / 15.2 | 3, 43.6 C |
| ch 9 1:2 ST090 | 18.9 / 9.8 | 69 / 129 | 76.1 % | 79 % at 584 MHz | 9.7 / 30.6 / 5.5 | 2, 42.2 C |
| ch 11 3:1 ST112 | 28.3 / 10.3 | 57 / 97 | 67.9 % | 69 % at 645 MHz | 3.0 / 1.7 / 3.4 (end of run) | 3, 42.2 C |

What limits it at this point:

- **The renderer's compute path:** 27-42 ms a frame of the GPU thread go to compute dispatches, 10-24 ms of that
  waiting for the GPU (results read back in the same frame).
- **Pipeline builds that never end:** the worker threads still use 50-65 ms of CPU a frame five minutes in; one large
  kernel fails to build on Adreno ("Failed to link shaders") and its dispatches are left out.
- **Heat:** thermal status 3 (skin 42-43 C) within five minutes; the GPU clock stays at 580-710 MHz.
- **Not the game's own threads:** its main thread uses 7-13 ms a frame, the next ones 4-10 ms.

## Render scale, handheld mode, flicker fix: 2026-12-23 evening

Build 07e8ea9 (Vulkan stage 2a338e3). ST020 Venom fight (ch 2 checkpoint 1:5), 150 s played before 90 measured
seconds, cover screen. Runs started at thermal status 1 but at different skin temperatures, and the same settings
gave 31.1 and 41.7 fps in two runs: read these as rough steps, not exact numbers. Later runs start at an equal skin
temperature (37.5 C or less).

| Setting | Scene size | fps avg / worst | p50 ms | late | GPU thread ms (draws / dispatches / present) |
|---|---|---|---|---|---|
| default | 1920x1080 | 19.4 / 13.6 | 57 | 90 % | 18.0 / 38.6 / 2.2 |
| MUA3_VK_SCALE3=2 | 1280x720, HUD full size | 31.1 / 16.2 and 41.7 / 34.8 | 45 and 22 | 70 % and 87 % | 12.8 / 10.1 / 4.3 and 10.0 / 4.5 / 8.7 |
| MUA3_DOCKED=0 (the game's handheld mode) | 1280x720 | 35.6 / 14.0 | 22 | 83 % | 9.6 / 7.9 / 7.8 |
| scale 2/3 + handheld | 853x480 | 38.7 / 14.0 | 25 | 44 % | 10.7 / 14.0 / 5.3 |

- **1280x720 is the phone's working size for now** (main chat's decision): by render scale 2/3 the HUD keeps its full
  size. 853x480 is visibly blocky and not faster in proportion: the renderer thread's own CPU time is over the 60 fps
  budget there too.
- **GPU time at 1080p:** 43.9 ms a frame in 125 passes and kernels; one colour + depth pass is split into 17.7 spans
  and takes 22.2 ms of it. At 1280x720: 25.7 ms.
- **Flicker (the red ground ring and effects):** fixed by the Vulkan stage's content compare of the game's table
  buffers. Counted from a screen recording of a played ST010 fight split into frames: without the fix the ground rings
  are in every second frame only; with it the ring under the played hero is in 12 of 12 consecutive frames and its red
  count moves smoothly over 178 frames. Left: the first frame of each explosion shows its glow cut along straight
  edges.
- **Performance hints (MUA3_ADPF=1 / 2):** 23.3 and 23.7 fps against 41.7 without, in runs that followed each other, so
  heat soak is mixed in: the GPU clock fell from 665 to 490 and 424 MHz. With the hints the renderer thread was no
  longer seen on the two fastest cores (6-7). No gain shown; off by default, to be measured again in reverse order.
- **Thread placement:** nothing is pinned. Without hints the renderer thread sits on cores 6-7 almost always; the
  game's main thread and its helpers move over cores 0-5.

**Correction on temperatures (2026-12-23, 19:00):** the skin temperatures in the tables above (42-43 C) came from
Android's cached list, which only changes when the thermal status changes; they show the last status step, not the
live sensor. The thermal status itself was right. From here on the script reads the live sensor ("Current temperatures
from HAL") and starts each run at 33 C or less; an idle phone on its charger sits near 31 C.
