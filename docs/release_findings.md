# Problems found, and how they were fixed

Written by `scripts/release_check.py` from `release_findings.json`: don't edit this file by hand. The automatic
check adds what it finds; `release_check.py fixed` and `add` record causes, fixes and what players reported.

## Open

### F010: Black boxes in the first mission's generator battle

- **Found:** 2026-12-15 by a player
- **What:** Reported on RecompLauncher, RTX 5080, v0.4.8. No errors in the log. Not reproduced yet; asked for a screenshot or an F4 capture. It may be F017 (that version's setup also built the light shaders without the optimiser when few workers fitted in memory); not confirmed.
- **Cause:** not known yet
- **Fix:** none yet

### F009: Odd rectangle of light in a laser corridor

- **Found:** 2026-12-10 by a player
- **Issue:** [#37](https://github.com/KaikoClanworth1/mua3-native/issues/37)
- **What:** Not reproduced. A player's video shows darker floor in a box around the team, which fits the characters' shadow map. Needs an F4 capture taken while it is on screen.
- **Cause:** not known yet
- **Fix:** none yet

## Needs a look (a person decides if it is a problem)

Nothing.

## Fixed

### F018: Garbled names in the end credits

- **Found:** 2026-11-23 by a player
- **Issue:** [#24](https://github.com/KaikoClanworth1/mua3-native/issues/24)
- **Cause:** Write marks are one per 4 KB page: of two vertex buffers on one page, the first to look used the mark up and the second kept its old contents.
- **Fix:** Each buffer remembers when it last looked, and marks used up since then count too. Tested with the start of the credits on Direct3D 11 and Vulkan. (46e6f52, c6e2770), not released yet

### F017: Black rectangles around moving lights

- **Found:** 2026-12-28 by a player
- **Issue:** [#66](https://github.com/KaikoClanworth1/mua3-native/issues/66)
- **Cause:** PCs with 8 logical CPUs or fewer, little memory or few setup workers built the tiled light shaders without the shader compiler's optimiser, and that code draws wrongly. Reproduced on an RTX 4080 SUPER with the same setting. Direct3D 11 only.
- **Fix:** These shaders are always built with the optimiser, and stored ones built without it are built again. Tested in the bomb corridor; the player has not confirmed it yet. (ce5731a), not released yet

### F016: No controller rumbles

- **Found:** 2026-12-15 by a player
- **Issue:** [#43](https://github.com/KaikoClanworth1/mua3-native/issues/43)
- **Cause:** The game's vibration commands were answered but never sent to a controller.
- **Fix:** They go to each player's own pad, strengthened and lengthened for pads with spinning-weight motors. Tested with simulated pads and the game's own commands in a fight; not yet felt on a real controller. (6b9a3d3), released in v0.4.11

### F015: Updates through RecompLauncher fail: d3dcompiler_47.dll could not be replaced (Access is denied)

- **Found:** 2026-12-15 by a player
- **Issue:** [#16](https://github.com/KaikoClanworth1/mua3-native/issues/16)
- **Cause:** RecompLauncher runs the setup from the game's own folder, so the setup itself has that folder's d3dcompiler_47.dll loaded and cannot replace it. Every update or repair after the first install, v0.4.6 to v0.4.10; reproduced with the published v0.4.10 setup.
- **Fix:** An equal file is left alone, and one the setup has loaded is moved aside before it is replaced. (944faaa), released in v0.4.11

### F008: Setup stops with 'Could not set up the C++ tools (vcvars64.bat)'

- **Found:** 2026-12-14 by a player
- **Issue:** [#41](https://github.com/KaikoClanworth1/mua3-native/issues/41)
- **Cause:** Microsoft's vcvars64.bat stops when PATH is very long (about 7,500 characters) or has quotes in it. Reproduced here; not confirmed on the player's PC.
- **Fix:** It runs with a short PATH, and its output goes to the build log when it fails. (cadc245), released in v0.4.9

### F007: Cutscene in slow motion, then crackling sound (Asgard)

- **Found:** 2026-12-13 by a player
- **Issue:** [#40](https://github.com/KaikoClanworth1/mua3-native/issues/40)
- **What:** After the ST090 cutscene the sound is updated about 100 times a second, not 200. The cutscene is timed by the sound. Doesn't happen by itself on our test PC, where the sound stays at 200.
- **Cause:** Windows 11 stopped honouring the game's 1 ms timer resolution (in the player's log a 1 s wait ended 11 ms late from the movie on). The sound clock's 1-2 ms sleeps then took about 10 ms, so it could not give 200 signals a second. Reproduced by taking the resolution away from outside: 65 updates a second on v0.4.8, and also on v0.4.9, whose fix (ca95760) only covers a slow sound device. The player has not confirmed it yet.
- **Fix:** The sound clock and the device feeder wait on high-resolution timers, which don't depend on it, and the game asks Windows to honour its timer resolution. Same test: 200 updates a second, no gaps. (56e0098), released in v0.4.10

### F006: Frame drops in fights (whole render targets copied many times a frame)

- **Found:** 2026-12-13 by a player
- **Issue:** [#16](https://github.com/KaikoClanworth1/mua3-native/issues/16)
- **What:** 15-18 copies a frame at Knowhere and about 40 at Asgard in players' logs, 3-5 ms a frame waiting for the GPU.
- **Cause:** Effects such as soft particles read the depth they are drawn against, and each such draw copied all of it first.
- **Fix:** Draws that don't write the depth read it in place. In the automatic check's fights at 4K with VSync: bomb escape 12.2 to 3.0 copies a frame, Asgard boss 17.8 to 0.1, late frames there about 7 % to 2 %. (f1991cb), released in v0.4.9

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

### F014: black screen in 3 of 15 runs

- **Found:** 2026-12-15 by the automatic check, in v0.4.7-10-g907a013-dirty
- **What:** fight4.png is almost black (c08-3.3-fight-1080p2x-vsync)
- **Where:** c08-3.3-fight-1080p2x-vsync, c10-2.1-fight-1080p-free, c11-3.1-fight-1080p2x-vsync
- **Cause:** Taken during the fade after GAME OVER > RETRY.
- **Fix:** The check looks again five seconds later.

### F013: memory growth in 4 of 15 runs

- **Found:** 2026-12-15 by the automatic check, in v0.4.7-10-g907a013-dirty
- **What:** memory grows 206.3 MB a minute (c03-2.1-fight-4k-vsync)
- **Where:** c03-2.1-fight-4k-vsync, c08-3.3-fight-1080p2x-vsync, c09-3.2-fight-4k-vsync, c10-2.1-fight-1080p-free
- **Cause:** Memory rises when a stage loads, then swings by about 500 MB without growing.
- **Fix:** The check now compares the low points at the start and the end of a fight.

### F012: frame drops in 4 of 15 runs

- **Found:** 2026-12-15 by the automatic check, in v0.4.7-10-g907a013-dirty
- **What:** 59.5 fps on average, 52.6 in the worst 5 s, 2.45 % of frames over 20 ms, longest 627.6 ms (c02-1.5-fight-1080p2x-vsync)
- **Where:** c02-1.5-fight-1080p2x-vsync, c03-2.1-fight-4k-vsync, c04-2.2-fight-1080p-free, c08-3.3-fight-1080p2x-vsync
- **Cause:** Single stops of the hidden test window; the game itself stayed at 60 fps with no frame over 22 ms.
- **Fix:** The check now needs many late frames, or a drop of the game's own frame rate.

### F011: flat boxes in 2 of 15 runs

- **Found:** 2026-12-15 by the automatic check, in v0.4.7-10-g907a013-dirty
- **What:** fight2.png: 2 single-colour boxes, the largest 32x80 at 288,48 colour [8, 28, 32] (c01-1.1-fight-1080p-free)
- **Where:** c01-1.1-fight-1080p-free, c11-3.1-fight-1080p2x-vsync
- **Cause:** The GAME OVER panel and a flat piece of background.
- **Fix:** The check only counts larger boxes.
