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
