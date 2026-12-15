# Problems found, and how they were fixed

Written by `scripts/release_check.py` from `release_findings.json`: don't edit this file by hand. The automatic
check adds what it finds; `release_check.py fixed` and `add` record causes, fixes and what players reported.

## Open

### F010: Black boxes in the first mission's generator battle

- **Found:** 2026-12-15 by a player
- **What:** Reported on RecompLauncher, RTX 5080, v0.4.8. No errors in the log. Not reproduced yet; asked for a screenshot or an F4 capture.
- **Cause:** not known yet
- **Fix:** none yet

### F009: Odd rectangle of light in a laser corridor

- **Found:** 2026-12-10 by a player
- **Issue:** [#37](https://github.com/KaikoClanworth1/mua3-native/issues/37)
- **What:** Not reproduced. Needs an F4 capture taken while it is on screen.
- **Cause:** not known yet
- **Fix:** none yet

### F007: Cutscene in slow motion, then crackling sound (Asgard)

- **Found:** 2026-12-13 by a player
- **Issue:** [#40](https://github.com/KaikoClanworth1/mua3-native/issues/40)
- **What:** After the ST090 cutscene the sound is updated about 100 times a second, not 200. The cutscene is timed by the sound. Not reproduced: the automatic check played this cutscene at 1080p 60 fps on v0.4.8 and at 4K 120 fps on a newer build, and the sound stayed at 200.
- **Cause:** not known yet
- **Fix:** none yet

## Needs a look (a person decides if it is a problem)

Nothing.

## Fixed

### F008: Setup stops with 'Could not set up the C++ tools (vcvars64.bat)'

- **Found:** 2026-12-14 by a player
- **Issue:** [#41](https://github.com/KaikoClanworth1/mua3-native/issues/41)
- **Cause:** Microsoft's vcvars64.bat stops when PATH is very long (about 7,500 characters) or has quotes in it. Reproduced here; not confirmed on the player's PC.
- **Fix:** It runs with a short PATH, and its output goes to the build log when it fails. (cadc245), not released yet

### F006: Frame drops in fights (whole render targets copied many times a frame)

- **Found:** 2026-12-13 by a player
- **Issue:** [#16](https://github.com/KaikoClanworth1/mua3-native/issues/16)
- **What:** 15-18 copies a frame at Knowhere and about 40 at Asgard in players' logs, 3-5 ms a frame waiting for the GPU.
- **Cause:** Effects such as soft particles read the depth they are drawn against, and each such draw copied all of it first.
- **Fix:** Draws that don't write the depth read it in place. In the automatic check's fights at 4K with VSync: bomb escape 12.2 to 3.0 copies a frame, Asgard boss 17.8 to 0, worst 5 seconds 55 to 59 and 44 to 58 fps. (f1991cb), not released yet

### F005: Every second frame lost with VSync during skill effects

- **Found:** 2026-11-20 by a player
- **Issue:** [#16](https://github.com/KaikoClanworth1/mua3-native/issues/16)
- **Cause:** With VSync on only one picture could wait for the screen, so a late one also held up the next.
- **Fix:** Two pictures can wait while VSync is on. (cf537f6), released in v0.4.8

### F004: Crash when CO-OP is opened

- **Found:** 2026-12-10 by a player
- **Issue:** [#38](https://github.com/KaikoClanworth1/mua3-native/issues/38)
- **Cause:** The network service gave the game an empty answer, which its own checks treat as fatal.
- **Fix:** The service answers as a console without a network does; later real LAN play was added (4eb6a6a). (8eb4cfe), released in v0.4.8

### F003: Invisible character effects

- **Found:** 2026-12-10 by a player
- **What:** Reported on RecompLauncher. The log had a shader that failed to compile (undeclared identifier smem).
- **Cause:** Shared memory was only declared in compute shaders; a few vertex and pixel shaders use it too.
- **Fix:** Those shaders get their own array. (dcb8b3c), released in v0.4.8

### F002: RB + Y shown in the tutorial when the button to press is X

- **Found:** 2026-11-20 by a player
- **Issue:** [#14](https://github.com/KaikoClanworth1/mua3-native/issues/14)
- **Cause:** While R, ZR or ZL is held the face buttons go by position, but the game's text named them by letter.
- **Fix:** The button names after R / ZR / ZL in the game's text are swapped as it is read (XBOX LETTERS). (bafb774), released in v0.4.8

### F001: Square blocks in explosions, missing ground rings

- **Found:** 2026-11-23 by a player
- **Issue:** [#23](https://github.com/KaikoClanworth1/mua3-native/issues/23)
- **Cause:** The game rewrites its decal data without our write tracking seeing it, so newly appeared decals were drawn from empty data.
- **Fix:** That data is now compared by content and sent to the graphics card when it changes. (72526fc), released in v0.4.7

## Not a problem

Nothing.
