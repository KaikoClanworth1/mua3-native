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

## The table-buffer wait, 2026-12-23 night

All rows: cover screen, scene drawn at 1280x720 (render scale 2/3, `MUA3_VK_SCALE3=2`) with the HUD at full size unless
the row says 1920x1080; on the charger; started at skin 33 C; 150 s of fight to warm up, then 90 s measured. Not yet the
warm (10 minute) measure the goal asks for.

| Scene | Vulkan stage | Scene size | fps avg / worst 5 s | late % | GPU busy, clock | GPU time a frame | Skin at the end |
|---|---|---|---|---|---|---|---|
| ch 2 ST020 | 56a239c | 1280x720 | 20.3 / 13.8 | 95 | clock fell 900 -> 342 MHz | - | 38 C |
| ch 1 ST010 | 56a239c | 1280x720 | about 52 / 47 in the fight | - | 730-1100 MHz | - | - |
| ch 9 ST090 | 56a239c | 1280x720 | 43.4 / 21.0 | 32 | - | - | - |
| ch 11 ST112 | 56a239c | 1280x720 | 29.3 / 13.2 | - | 342 MHz | - | 38 C |
| ch 2 ST020 | 4964cfd | 1280x720 | 48.4 / 43.0 | 62 | 98 %, 696 MHz | 22.7 ms, 109 passes | 44.8 C (status 2) |
| ch 2 ST020 | 4964cfd | 1920x1080 | 29.4 / 23.4 | 90 | 96 %, 717 MHz | 40.5 ms, 149 passes | 44.9 C (status 3) |
| ch 11 ST112 | 4964cfd | 1280x720 | 55.0 / 47.5 | 19 | 86 %, 711 MHz | 16.6 ms, 54 passes | 44.5 C (status 3) |

- **What held ST020 and ST112 back on 56a239c** was a wait, not heat: the renderer waited about 15 ms a frame for a
  table buffer read from the game's memory. While it waited the GPU idled and Android lowered its clock to 342 MHz,
  which made every wait longer. Stage 4964cfd serves those tables by a copy on the GPU; the wait reads 0.00 ms.
- **Now the GPU is the limit**, and heat with it: at 98 % busy the clock settles near 700 MHz and the skin reaches
  44-45 C (thermal status 2-3) within four minutes from 33 C. The scene's colour + depth pass is 10.8 ms of the
  22.7 ms, still cut into 9.6 spans.
- **CPU, ST020 at 1280x720:** renderer thread 11.4 ms a frame, busiest game thread 8.7, the game's main thread 6.8; 1.6
  cores in all. No thread spins.
- **Copy-back thinning (`MUA3_VK_COPYBACK_THIN=1`, a measuring switch):** 47.8 fps against 48.4, no gain.
- **The ch 1 number on 56a239c** first read 53.8: the heroes died and 25 s of the game-over fade were counted. The
  script now counts only frames of the fight (150 draws or more) and reports the share as `fight_pct`.
- **A locked phone:** during a cool-down of more than ten minutes the phone locks itself and a game started then gets
  no surface. Test builds (debuggable) started with `MUA3_OVER_LOCK` show the game above the lock screen; the phone
  stays locked. Players' builds ignore it.

## More scenes, heat at 30 fps, where the GPU time goes: night of 2026-12-23

Same conditions as the table above (cover screen, charger, start at skin 33 C, 150 s + 90 s).

| Scene | Vulkan stage | Scene size | fps avg / worst 5 s / last minute | GPU busy, clock | GPU time a frame | Skin at the end |
|---|---|---|---|---|---|---|
| ch 1 ST010 | 4964cfd | 1280x720 | 47.5 / 45.0 / 47.2 | 86 %, 660 MHz | 16.9 ms | 44.6 C (status 2) |
| ch 1 ST010 | a04b9c8 | 1920x1080 | 25.9 / 24.5 / 26.1 | 93 %, 645 MHz | 39.6 ms | 43.3 C (status 2) |
| ch 9 ST090 | 4964cfd | 1280x720 | 44.1 / 34.4 / 43.4 | 98 %, 700 MHz | 24.1 ms | 44.9 C (status 3) |
| ch 2 ST020 | a04b9c8 | 1280x720 | 46.9 / 39.0 / 46.0 | 99 %, 670 MHz | 20.4-21.9 ms | 44.9 C (status 2) |
| ch 2 ST020, `MUA3_VK_DEPTH_GENERAL=1` | a04b9c8 | 1280x720 | 44.8 / 41.2 / 43.5 | 97 %, 679 MHz | 23.4 ms | 44.8 C (status 2) |
| ch 2 ST020, capped at 30 fps, 10 min + 2 min | 4964cfd | 1280x720 | 29.8 / 29.1 / 29.8 | 73 %, 525-607 MHz | 22.0 ms | 44.1 C (status 2) |

- **A 30 fps cap does not keep the phone cool.** Skin by minute: 35.7, 37.4, 38.5, 38.9, 39.6, 40.1, 40.6, 41.2, 41.8,
  41.9, 43.6, 44.3 C. Android lowers the GPU clock to fit the lighter load and the GPU stays three-quarters busy. Heat
  follows the GPU cost of a frame; a 60 fps lock on a warm phone needs about 10 ms a frame at the 600-700 MHz the phone
  settles at, against 17-24 ms now.
- **Resolution:** ch 1 at 1920x1080 takes 39.6 ms of GPU time a frame, at 1280x720 16.9 ms.
- **Where the time goes** (`MUA3_VK_GPU_TIMES=2`, ST020 at 1280x720): six full-screen draws that test stencil and sample
  the depth buffer take about 13 of 20-22 ms (7.0 ms for three draws in one piece of the scene pass, then 2.7, 1.8 and
  1.7 ms for one draw each). The geometry pass of 140 draws takes 2.0 ms and all geometry pieces of the scene pass
  together under 1 ms. Keeping the scene pass in fewer pieces (`MUA3_VK_DEPTH_GENERAL=1`) therefore gains nothing here.
- **A start in portrait:** one run started behind the portrait lock screen kept a 1080x2520 swapchain for the whole run
  (its result is void). Stage a04b9c8 asks the surface's size again after a new swapchain; the case has not come up
  again, so the fix is not confirmed on the phone.

## Pixel shaders without the alpha-test discard: 2026-12-24

Cover screen, on the charger, start skin at most 33 C, 150 s played before 90 s measured (the short protocol, not the
10-minute warm one). "Late" is the share of frames over 20 ms.

| Scene | Vulkan stage | Scene size | fps avg / worst 5 s / last minute | p99 ms, late | GPU busy, clock | Skin at the end |
|---|---|---|---|---|---|---|
| ch 2 ST020, `MUA3_VK_KEEP_ALPHA_TEST=1` (the shaders as before) | b1938bd | 1280x720 | 45.5 / 42.4 / 44.3 | -, 83.7 % | 96 %, 687 MHz | 44.8 C |
| ch 2 ST020 | b1938bd | 1280x720 | 59.5 / 56.7 / 59.4 | 24.1, 6.2 % | 72 %, 540 MHz | 42.5 C |
| ch 2 ST020 | b1938bd | 1920x1080 | 58.8 / 53.3 / 59.2 | 26.3, 3.9 % | 75 %, 735 MHz | 45.2 C (status 3) |
| ch 9 ST090 | b1938bd | 1280x720 | 58.9 / 53.6 / 58.5 | 23.8, 6.7 % | 70 %, 589 MHz | 43.2 C (status 2) |
| ch 1 ST010 | b1938bd | 1280x720 | 59.8 / 58.8 / 59.9 | 20.3, 1.6 % | 76 %, 443 MHz | 41.1 C (status 1) |
| ch 11 ST112 | b1938bd | 1280x720 | 59.5 / 58.7 / 59.6 | 33.7, 9.2 % | 64 %, 409 MHz | 41.3 C (status 2) |

- **What changed:** every generated pixel shader ended with a run-time alpha-test block holding a `discard`. A shader
  that can discard makes the Adreno run depth and stencil tests after shading, so the six full-screen lighting draws
  shaded every pixel and the stencil test threw most away afterwards. Stage b1938bd builds the shader without that block
  for draws whose alpha test is off. GPU time a frame in ST020 at 1280x720 (`MUA3_VK_GPU_TIMES=2`): 22.3 ms with the old
  shaders, 12.0-12.5 ms with the new ones in the same build; the piece with three of the lighting draws 7.3-8.0 -> 2.4-2.5 ms.
- **Picture:** checked in three fight shots a run and a contact sheet of a screen recording of ST020: lighting, ink
  lines, target rings and the floor grates (alpha cut-outs) are right.
- **Optimising the shaders offline** (spirv-opt -O on the six lighting shaders, loaded through `shader_override`) had
  gained about 2 of 22 ms before this stage and no frame rate; dropped.
- **Not locked yet.** The averages are at 60 but 1.6-9.2 % of frames are late and the worst 5 s is under 58 in ST020 and
  ST090. The GPU has room in every scene, so what is left is on the CPU side (next section).
- **1920x1080** now reaches the same frame rate in ST020 but heats the phone to status 3 within four minutes; 1280x720
  stays the phone's default.

## Where the late frames come from: 2026-12-24

`MUA3_LATE_LOG=1` writes, for every frame over 22 ms, each thread's CPU time in that frame and in the one before.
ST020 at 1280x720 on Vulkan stage 41572a9 (59.3 fps, 4.2 % late), the last 100 s of the fight, 154 late frames:

- **62 % are the GPU thread, in bursts.** 95 frames (mean 34.9 ms) have the GPU thread at 15-39 ms of CPU against its
  normal 8-14 ms. They come in about 14 bursts of 4-8 frames in a row. No shader or pipeline is built in that time; in
  a third of the bursts the game's main thread is also long in the first frame (something spawns). With the Vulkan chat.
- **38 % are single frames of 22-27 ms** in which the game's main and render threads run about double (9.9 and 9.4 ms
  against 4 and 5.5) and the GPU thread is normal.
- The GPU thread is never waiting in a late frame of the first kind, and the timeline (`MUA3_NVN_TIMELINE`) shows it
  idle before a late frame of the second kind: nothing is late because of a wait or a timer.
- **Tried, no clear gain** (ST112, 60 s measured each, late frames 1.9-7 % with 4.3-9.2 % in plain runs, which is inside
  the spread between runs): Android performance hints (`MUA3_ADPF=1`, `2`, and with `MUA3_ADPF_TARGET_MS=4` so the
  system sees the frame threads as over budget), and `MUA3_PRIME=2` / `3` (the busiest frame threads only on the two
  4.47 GHz cores). The game's threads sit on the 3.53 GHz cores at 2.0-2.7 GHz; the two fastest cores stay at their
  lowest clock.
- The draw path of the GPU thread by section (`MUA3_VK_DRAW_PROF=1`, same scene): of 8.0 ms a frame, textures made
  ready 2.1-2.6, constants and descriptor sets 2.2-2.4, pass, state and the draw call 1.6-1.8, the rest under 0.5 each.

## The texture a kernel writes, and story movies: 2026-12-24

- **The late-frame bursts were one texture.** `MUA3_VK_SLOW_LOG=15` (Vulkan stage 8782302) showed the bursts as "textures
  decoded: 2 (2 again after a write), 6.3 MB" at 17-25 ms a frame, 13 ms of it waiting for the GPU: a 960x540 image a
  compute kernel of the game writes was read back and decoded on the CPU every frame the kernel ran. Stage ca38d99 fills
  it on the GPU. ST020 at 1280x720, same build, after second 170: slow frames with a decode of 5 ms or more 17 -> 0,
  late frames 63 -> 22; a run with the fix: 59.8 fps avg / 59.2 worst 5 s, p99 20.7 ms, 1.9 % late (with a screen
  recording running).
- **Left on the GPU thread:** about three presents in 80 s that block for 50-70 ms without waiting for the GPU. With
  the Vulkan chat.
- **First fight after an update:** about 25 of the game's compute kernels are translated when first used; with a cold
  shader cache that stalled one run for 4.2 s (two frames). Once per version.
- **Story movies** had no decoder on Android (black picture, subtitles only). src/android/video_android.cpp uses the
  phone's H.264 decoder: 1920x1080 at 2.8 ms a picture.
- **Test builds after the 0.4.14 release** need `build_apk.py --version-code` above 414000 until master's tag is merged,
  or Android refuses them as a downgrade.

## The eight other scenes at 1280x720: 2026-12-24 morning

Short protocol (150 s played, then 90 s measured), cover screen, on the charger, scene at 1280x720 with the full-size
HUD (`MUA3_VK_SCALE3=2`, the phone default), late-frame and slow-frame logs on. Start at 35.4-36.0 C skin, end at
42-43.5 C (thermal status 2). ST030 on 3ba848d, the others on b681e03 (Vulkan stage 7074bcb). These are not warm runs:
the 10-minute runs of the locked-60 check are still to do.

| Scene | Stage | fps avg | worst 5 s | last min | p50 ms | p99 ms | late % | GPU % | GPU MHz | GPU thread % | cores busy |
|---|---|---|---|---|---|---|---|---|---|---|---|
| ch 3 2:1 | ST030 | 59.8 | 58.4 | 59.9 | 16.66 | 20.76 | 1.7 | 79 | 402 | 58 | 1.74 |
| ch 8 3:3 | ST081 | 59.8 | 58.8 | 59.8 | 16.61 | 23.84 | 6.2 | 72 | 482 | 60 | 1.46 |
| ch 6 1:6 | ST060 | 59.9 | 59.6 | 59.9 | 16.65 | 20.55 | 1.8 | 73 | 364 | 53 | 1.45 |
| ch 4 2:2 | ST040 | 59.7 | 57.5 | 59.6 | 16.57 | 22.64 | 4.5 | 77 | 483 | 73 | 1.86 |
| ch 9 3:2 | ST091 | 59.3 | 58.1 | 59.3 | 16.61 | 36.02 | 7.5 | 67 | 503 | 61 | 1.62 |
| ch 5 1:6 | ST050 | 59.6 | 57.8 | 59.6 | 16.65 | 22.43 | 2.7 | 76 | 426 | 67 | 1.85 |
| ch 10 2:1 | ST101 | 59.9 | 59.0 | 59.9 | 16.68 | 20.55 | 3.0 | 64 | 417 | 51 | 1.37 |
| ch 7 0:4 | ST070 | 60.0 | 59.8 | 60.0 | 16.64 | 21.80 | 2.9 | 69 | 479 | 54 | 1.40 |

- Against the locked-60 bar (average 59.5+, worst 5 s 58+, under 1 % late): the averages hold except ST091; the worst
  5 s misses in ST040 and ST050; **no scene is under 1 % late frames.**
- **The 50-70 ms presents were the test's own screenshots.** With the present split in parts (7074bcb), the three long
  presents of every run sit in "after" with 14-19 ms of "blit and submit", each at a `shot shots/fightN.bmp` command
  of phone_run. Not a fault of the game.
- **What is left in the present** is the present call itself ("shown") taking 20-26 ms, now and then 38-55 ms, with no
  wait for the GPU: ST091 22 times, ST081 9, ST040 9, ST050 5, ST101 2, ST070 1, ST060 0 in the measured part and the
  minute before. No fixed distance between them. With the Vulkan chat.

## The present call, the frame-rate hint, what a late frame is made of: 2026-12-24

Same short protocol and settings as the table above. fps avg / worst 5 s / late %.

| Scene | Run | Result | GPU thread busy |
|---|---|---|---|
| ST020 | plain, 7074bcb | 59.9 / 58.9 / 5.2 | 60 % |
| ST091 | plain (five runs) | 59.3 / 58.1 / 7.5, 59.7 / 57.6 / 4.0, 59.6 / 56.9 / 5.3, 59.7 / 56.9 / 5.9, 59.9 / 59.5 / 2.3 | 54-61 % |
| ST091 | frame-rate hint (three) | 59.9 / 59.5 / 2.2, 59.7 / 56.6 / 3.5, 59.6 / 56.4 / 2.5 | 62-64 % |
| ST091 | present on its own thread | 59.9 / 58.4 / 4.5 | 62 % |
| ST040 | plain (three) | 59.7 / 57.5 / 4.5, 59.8 / 58.8 / 6.9, 59.5 / 54.3 / 3.9 | 72-73 % |
| ST040 | frame-rate hint (three) | 59.2 / 56.0 / 3.7, 59.6 / 57.3 / 4.0, 59.9 / 59.2 / 3.5 | 66-78 % |
| ST040 | present on its own thread | 59.9 / 58.1 / 5.1 | 58 % |

- **Runs of one scene differ a lot** (ST091 plain: 2.3 to 7.5 % late). One run proves nothing here; three each way is
  the least.
- **The frame-rate hint** (`Surface.setFrameRate(60)` on each new surface, GameActivity): late frames 2.7 % against
  5.0 % on average in ST091 and 3.8 % against 5.1 % in ST040. The worst 5 s does not change. On by default since
  6df462f; `MUA3_SURFACE_FPS=0` turns it off. The cover screen stayed at 120 Hz through a whole fight either way
  (61 samples, one every 5 s), and nothing else asks the system for a rate.
- **The present on a thread of its own** (`MUA3_VK_ASYNC_PRESENT=1`, Vulkan stage 5c5baa1): the present call itself
  takes 1-10 ms on many frames of the heavy scenes, and now and then 20-55 ms. On its own thread that time leaves the
  GPU thread (ST040: 72 -> 58 % busy, GPU-thread frames of 15 ms or more 2409 -> 294), but late frames stay the same.
  A test switch still; home, lock and rotate are not tried with it.
- **What a late frame is made of** (`MUA3_LATE_LOG`, which now counts memory faults, system calls by number with the
  time inside them, and the time the main and GPU threads waited for a core):
  - No thread waits for a core (0.0-0.5 ms). Threads are not short of cores.
  - All threads together use 17-30 ms of CPU in most late frames: the frame is late from waiting, not from work.
  - In late frames the game makes 3-4 times its usual lock and condition calls (0x1B, 0x1C, 0x1D), IPC calls (0x21)
    and yields (0x0B); the worst ones (60-70 ms, about one every ten seconds in ST091/ST040) have 900-1300 of each,
    600-900 yields and 11 threads created and ended: the game's own burst of loading or spawning.
  - The calls themselves are cheap here: unlock 9 us, signal 1 us, address signal 8 us, IPC 40-60 us, 11 thread
    starts under 1.5 ms. The kernel layer is not what makes these frames long.
  - About 70 % of late frames have a GPU-thread frame of 16 ms or more within 45 ms, but 8-12 % of all GPU-thread
    frames are that long, so by chance alone it would be about 45 %: a part of the late frames, not all.
  - One game thread takes 79 memory faults every frame (write tracking of a page it writes each frame): steady, a few
    tenths of a millisecond, not a cause of late frames.
- **Memory:** the game holds 3.0 GB (2.5 GB of it its own data) in an ST091 fight, graphics memory not counted.

## All 12 scenes, the GPU thread in ST040 and ST050, warm runs: 2026-12-24 afternoon

All 12 scenes on 6df462f (Vulkan stage e8dd35c, frame-rate hint on, scene at 1280x720), short protocol (150 s + 90 s),
start at 36 C skin, end at 41.5-43.7 C, one run each:

| Scene | Stage | fps avg | worst 5 s | last min | p99 ms | late % | GPU % | GPU MHz | GPU thread % |
|---|---|---|---|---|---|---|---|---|---|
| ch 2 1:5 | ST020 | 59.8 | 58.8 | 59.9 | 21.2 | 3.1 | 77 | 440 | 66 |
| ch 1 0:1 | ST010 | 59.9 | 59.4 | 59.9 | 24.6 | 6.7 | 75 | 400 | 66 |
| ch 9 1:2 | ST090 | 59.7 | 56.6 | 59.5 | 21.3 | 2.8 | 70 | 489 | 61 |
| ch 11 3:1 | ST112 | 59.6 | 57.2 | 59.5 | 21.9 | 3.7 | 72 | 368 | 63 |
| ch 3 2:1 | ST030 | 59.8 | 58.4 | 59.7 | 21.5 | 2.5 | 77 | 409 | 69 |
| ch 8 3:3 | ST081 | 59.8 | 58.2 | 59.7 | 21.0 | 2.8 | 69 | 521 | 64 |
| ch 6 1:6 | ST060 | 59.9 | 59.2 | 59.8 | 20.0 | 1.2 | 75 | 352 | 63 |
| ch 4 2:2 | ST040 | 59.1 | 56.0 | 59.0 | 24.3 | 4.2 | 76 | 486 | 81 |
| ch 9 3:2 | ST091 | 59.5 | 56.4 | 59.6 | 24.1 | 3.3 | 75 | 522 | 60 |
| ch 5 1:6 | ST050 | 58.0 | 53.2 | 57.8 | 24.8 | 5.5 | 70 | 391 | 83 |
| ch 10 2:1 | ST101 | 59.8 | 58.8 | 59.8 | 24.6 | 5.8 | 62 | 493 | 61 |
| ch 7 0:4 | ST070 | 59.4 | 57.5 | 59.4 | 25.1 | 4.1 | 72 | 468 | 65 |

(ST060 on 5007ec4, after a first try that did not reach the level.) Against the eight scenes of the morning the frame-rate
hint shows no gain: taken over all scenes it has **no measurable effect** (the three-run comparison above was inside the
spread between runs). It stays on; no harm was seen.

- **In ST040 and ST050 the GPU thread saturates.** In 12-13 of 29 five-second windows it is 88-96 % busy, the frame's
  median goes to 17-18 ms and the rate to 53-57 fps. No other scene has such a window. The draw path by section
  (`MUA3_VK_DRAW_PROF=1`, frames of 15 ms or more): ST050 textures made ready 5.3 ms, constants and sets 4.1, pass,
  state and draw call 2.4; ST040 constants and sets 6.0, textures made ready 2.6, pass, state and draw call 2.6; ST020
  for comparison 4.0 / 2.7 / 2.8. With the Vulkan chat (per-draw texture checks first).
- One run each on ST050, not decided: plain 59.3 / 56.5, present on its own thread 59.8 / 58.6, GPU thread on the
  fastest cores (`MUA3_PRIME=1`) 59.4 / 57.2, both 59.4 / 57.9.

**Warm runs: the short protocol only ever saw a cool phone.** 10 minutes played, then 2 minutes measured, 0500161
(same renderer), start at 36 C, on the charger at 100 %:

| Scene | fps avg | worst 5 s | late % | GPU busy, clock | Thermal status, skin |
|---|---|---|---|---|---|
| ST050 | 53.1 | 41.3 | 25 | 89 %, 300 MHz | 3, 45.7 C |
| ST040 | 38.8 | 31.1 | 77 | 95 %, 249 MHz | 3, 45.4 C |
| ST020 | 46.4 | 36.8 | 53 | 92 %, 257 MHz | 3, 45.5 C |
| ST090 | 49.8 | 36.6 | 35 | 84 %, 326 MHz | 3, 44.0 C |

- ST040 by time: 60.0 fps until about minute 4 (GPU 73-78 % busy at 443-525 MHz, skin 43-44 C, status 2). Status 3
  ("severe") from about second 370 at 46.1 C; from then the GPU clock sits at 222 MHz, the GPU is 97-99 % busy and the
  rate is 33-48 fps.
- So the locked-60 bar fails on heat, in every scene tried, and nothing measured in 240 s says anything about it.
  Before the throttle the GPU needs about 12.5 ms a frame at 443 MHz for a 1280x720 scene.

## Heat: what does and does not change it, 2026-12-24 evening

All on 0500161, cover screen, on the charger at 99-100 %, start at skin 36 C, one run each unless said.

| ST040, 10 min + 2 min | fps avg / worst 5 s | late % | GPU busy, clock | Status 3 reached | Skin at the end |
|---|---|---|---|---|---|
| plain (from the table above) | 38.8 / 31.1 | 77 | 95 %, 249 MHz | about second 370 | 45.4 C |
| scene at 640x360 (`MUA3_VK_SCALE3=1`) | 55.6 / 46.0 | 14 | 80 %, 243 MHz | about second 465 | 45.7 C |
| present on its own thread (`MUA3_VK_ASYNC_PRESENT=1`) | 34.8 / 23.0 | 84 | 98 %, 205 MHz | not noted | 45.5 C |
| capped at 40 fps (`MUA3_FPS_LIMIT=40`) | 33.9 / 24.7 | n/a (cap) | 89 %, 232 MHz | about second 460 | 45.8 C |

- **A 40 fps cap holds 40.0 for about 11 minutes and then falls like the rest.** Skin 37.9 C at the start of the
  fight, status 1 after about a minute, status 2 after about 2.5 minutes, status 3 at 45.1 C after about 7.7 minutes;
  the GPU sat at 342 MHz and 65-80 % busy the whole time. Around minute 10.5 the phone cut the GPU to 222 MHz and the
  rate went to 34 fps. This matches the 30 fps run of 2026-12-23: Android lowers the GPU clock to fit the lighter load,
  and the phone heats almost as fast.
- **A third of the pixels buys about 90 seconds.** At 640x360 the GPU total is 10.3-13.6 ms a frame at 337 MHz against
  12.4-12.6 ms at about 400 MHz for 1280x720, with the same 72 % busy. The parts that shrink with pixels are the
  full-screen draws (2.52 to 1.05 ms); the geometry pass of 520-740 draws (3.65 to 2.81 ms), the 1024x1536 shadow pass,
  the copies of kernel results and the kernels do not.
- **The processor is slowed by heat status too, and `scaling_max_freq` does not show it.** Cores 0-5 in a fight run at
  1.2-1.3 GHz on average and never above 2 GHz; the highest clock used steps down with the status: 2746 MHz at status 0,
  1997 at status 1, 1363-1555 at status 2 (reached about 150 s into a fight). So the "cool" short protocol already
  measures a slowed processor in its last minute.
- **Android's performance hint changes nothing.** `MUA3_ADPF=1` with a 9 ms target on ST050: 59.0 / 55.2 and
  58.3 / 50.9 against plain 58.9 / 56.1 and 59.3 / 56.5, with the same processor clocks.
- **Thin copy-backs (`MUA3_VK_COPYBACK_THIN=1`, measurement only) change nothing:** ST040 short protocol 57.2 fps,
  GPU 72.7 % busy, GPU thread 82 % against plain 58.5 fps, 72.1 %, 77 %.
- **At the title screen the phone stays cool:** 32.7 to 36.6 C in 9 minutes, 0.95 cores busy, GPU 66 % at 160 MHz.

So a 60 fps lock that survives a long session needs clearly less power per second in a fight, and neither the frame
rate nor the scene size is the lever that gives it. What the power goes to at 40 and 30 fps is the next measurement.

**What the load does when the rate is capped** (ST040, 150 s + 90 s, one run each, 0500161):

| Cap | fps | Skin after 4 min, status | GPU busy, clock | Game thread | GPU thread | Main thread |
|---|---|---|---|---|---|---|
| none | 58.5 | 43.8 C, 2 | 72 %, 416 MHz | 85 % of a core | 80 % | 35 % |
| 40 | 39.9 | 42.0 C, 2 | 71 %, 334 MHz | 64 % | 62 % | 31 % |
| 30 | 29.9 | 40.3 C, 1 | 67 %, 306 MHz | 51 % | 57 % | 29 % |

At half the rate the GPU still does about two thirds of the work a second (busy x clock: 300, 237, 204) and the three
busy threads together still 1.4 cores against 2.0. Part of that is the lower clocks the phone picks for a lighter
load; the main thread's share hardly moves at all. A cap slows the heating (1.8 C less after 4 minutes at 40, 3.5 C at
30) but at 40 fps not enough to stay under status 3 in a 10-minute fight.

The build left installed on the phone on the evening of 2026-12-24 is the normal, non-debuggable 0.4.14-95-g1c329f2.

## Cool mode (30 fps), 2026-12-25

A launcher option, off by default: "COOL MODE (30 FPS)". The game keeps its 60 fps timing (which follows the real
frame time) and is held at 30; the screen is told 30 and the Fold 7's cover screen then runs its 30 Hz mode.

Pacing. The screen refreshes 0.54 % faster than it reports (16.576 ms at "60", 33.153 ms at "30"; SurfaceFlinger's
frame timeline, `dumpsys SurfaceFlinger --frametimeline -all`, the game layer's present times). A timer at 33.33 ms
drifts against that: 6 of 1008 frames were on screen twice at the idle title (the game's own 30 fps mode: 5 of 756;
the normal 60 fps mode has the same slip, 9 of 1007). With the frames paced by the screen's refresh signal
(src/android/vsync_pacer.cpp) all 1500 sampled title frames were on screen for exactly one 30 Hz refresh (four
refreshes of 120 Hz). Leaving the screen at 120 or 60 Hz was worse (3/4/5 and 2/4/6 refreshes mixed, 14 and 9 %).

Game speed against the 60 fps mode, same build: the title's "PRESS +" pulse 1.017 s against 1.019 s (screen
recording); the same scripted 3 s walk and jump from the chapter 1 start end in the same place in both
(screenshots at fixed times); four dialogue lines of the chapter 1 start take 13.0 s against 12.5 s (recording
read at 2 frames a second).

Heat, one run: chapter 4 2:2 (ST040), 15 minutes of fight from 35.8 C, on the charger, commit of this section.

| | 60 fps (fd7e4ae, 12 min) | cool mode (15 min) |
|---|---|---|
| frame rate, last 2 min | 39.0, worst 5 s 32.1 | 30.2, worst 5 s 30.0 |
| heat status at the end | 3 (45.5 C) | 2 (42.8 C); 1 after 2.3 min, 2 after 8.6 min, never 3 |
| GPU | 91 % at 232 MHz (throttled) | 64 % at 277 MHz |
| frames on screen longer than 36 ms | - | 14 of 13,520 sampled in the fight (0.10 %); none in the last 2 minutes |
| game frame time, last 2 min | p50 27.6, p99 40.1 ms | p50 33.16, p99 33.47 ms |

Not tested: a session longer than 15 minutes, the inner screen, a phone without a 30 Hz screen mode.

## The renderer of 9ab7758 on the phone, 2026-12-25 (last measuring: the owner stopped the Android speed work here)

One run each unless said; 150 s warm-up and 90 s measured from 36 C, draw profile on.

| Scene | before (e8dd35c) | 9ab7758 |
|---|---|---|
| ST050 cool | 58.0-59.3 fps, 5.5 % late; textures made ready 5.26 ms, constants and sets 4.11 | 59.7 fps, 2.5 % late; 1.39 and 3.36; GPU thread 12.1 ms |
| ST040 cool | 59.1 fps, 4.2 % late; 2.60 and 5.95 | 57.6 fps, 6.8 % late; 1.89 and 4.43; GPU thread 15.4 ms |
| ST050 after 10 min | 53.1 fps, worst 5 s 41.3 | 56.1, worst 5 s 44.3, status 3 |
| ST040 after 10 min | 38.8 fps, worst 5 s 31.1 | 39.0, worst 5 s 32.1, status 3, GPU at 232 MHz |

Constant buffers with dynamic offsets (on by default, MUA3_VK_NO_DYNAMIC_OFFSETS=1 turns them off), ST040, four
runs in turn. On the Adreno 830 they do not help: at the same CPU clocks and heat status the GPU thread took 15.4 ms
a frame with them and 11.3 ms without.

| Run | fps | late % | GPU thread ms | constants and sets | state and the draw call | status | CPU clocks, mean MHz |
|---|---|---|---|---|---|---|---|
| on | 59.0 | 3.1 | 14.65 | 4.20 | 2.42 | 3 | 1258 / 1374 |
| off | 59.8 | 2.4 | 11.28 | 3.39 | 1.64 | 2 | 1435 / 1694 |
| on | 57.6 | 8.5 | 15.43 | 4.49 | 2.61 | 2 | 1481 / 1673 |
| off | 59.2 | 4.2 | 13.57 | 4.24 | 1.92 | 2 | 1336 / 1488 |

The new build refused no kernel or pipeline beyond the four compute kernels already known.
