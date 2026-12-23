# Android plan

Goal: MUA3 Native on Android (arm64), tested on the owner's Galaxy Z Fold 7 (Adreno 830): boots, plays the story
with sound, controller and touch, saves, holds a steady frame rate on both screens, with its own launcher in the
same APK and the game installed on the phone from the player's own dump.

Status: plan (2026-12-23). Nothing is built yet. Work happens on the branch `claude/android-0a4e04`.

## The three decisions

| Question | Choice | Short reason |
|---|---|---|
| How the game's code runs | **Directly**: the game's own AArch64 code, loaded from the player's dump and run on the phone's CPU | No game code in the APK, no hour-long build, full speed |
| How it draws | **A Vulkan backend** behind `gpu::Renderer`, with a SPIR-V output added to the existing shader compiler | Memory and driver control on a phone; DXVK's needs are the bigger unknown |
| How it installs | **On the phone**, from the player's `.nsp` / `.xci` and `prod.keys`, with the existing installer code | Nothing derived from the game is distributed |

## 1. Game code: run it directly

The Windows port translates the game's AArch64 code to C++ and compiles it for x64. A phone already is AArch64, so
the Android build loads the modules (`rtld`, `main`, `subsdk0`, `subsdk1`, `sdk`: 107.8 MiB, about 35 MiB of it
code) at their guest addresses and runs them as they are. Guest address = host address.

No emulation and no JIT: the CPU executes the game's own instructions. The loader patches, once at load, the few
instructions that cannot run in an Android process, each into a branch to a small stub:

| Instruction | Why | Stub |
|---|---|---|
| `svc #n` | would be a Linux system call | saves the registers, switches to the host stack, calls `Kernel::HandleSvc` |
| `mrs x, tpidrro_el0` | the guest's thread pointer; Linux keeps this register at 0 | loads it from the thread's block |
| `mrs / msr tpidr_el0` | this register is the Android C library's own thread pointer | reads / writes the thread's block instead |
| `mrs x, cntpct_el0`, `cntfrq_el0` | the game expects 19.2 MHz | the kernel's tick value |

That is 160 instructions in all, every one in `sdk` or `rtld` (see "Scan results" below). `cntfrq_el0` is never
read.

What it replaces, compared with compiling the recompiled C++ for arm64:

| | Direct | Recompiled C++ for arm64 |
|---|---|---|
| Game code in the APK | none | all of it (about 1 GB of C++ compiled into the library) |
| Player needs a PC | no | yes, with the NDK, for about an hour, or the code is shipped |
| Runtime to port | stubs, loader patcher, hooks as entry patches | `recomp_rt.h` (1,314 lines of SSE), soft-float, memory ordering of generated code |
| Speed | the original code | original code translated twice |
| Code mods (IPS) | applied to memory, nothing to build | need a compiler |

### What has to be written

- **`src/core/cpu/direct/`**: a `cpu::Core` / `cpu::CoreFactory` for arm64. The rest of the runtime uses only
  `Run`, `Halt`, `Reg`, `SetReg`, `PC`, `SetPC`, `SP`, `SetSP`, `SetTpidrroEl0`, `SetFpcr`, `RunOnCore`, `Create`,
  `Override`, `InvalidateAll`.
- **Stubs in assembly**: SVC entry and exit, guest call from host and its return, hook entry. `recomp::State`
  stays the register block that hooks and `nvn_hle.cpp` read, so they compile unchanged (a small header with
  `State`, `V128`, `Fn`, `Rd`, `Wr` replaces `recomp_rt.h` on arm64).
- **x18**: Android reserves it (the C library keeps its shadow call stack there) and the game uses it as an
  ordinary register. Every stub swaps guest and host x18. The fault handler is registered with the raw system
  call and starts in assembly for the same reason.
- **Hooks**: the 35 `FunctionOverride` hooks (menus, HUD, camera, all in `main`) become entry patches with a
  trampoline for the original. One entry starts with a `CBZ` and needs its first instruction relocated by hand.
- **NVN**: today the lookups are caught in `Dispatch`. Directly: hook the lookup function and hand back stub
  addresses for the 25 named functions and the command-buffer wrappers. The three hottest are called about 3,240
  times a frame each, so their stubs save only x0-x7, x30, sp and v0-v3.
- **Memory**: no single 512 GB reservation (many Android kernels give a process 512 GB in all). Separate
  reservations for code, heap, alias, stack and kernel map, reported to the game through `svcGetInfo`; the fixed
  layout constants become values chosen at start. Page bitmaps cover only those ranges.
- **Write tracking**: `mprotect` and a SIGSEGV handler on its own stack, in place of `VirtualProtect` and the
  vectored handler. System calls into protected pages fail with EFAULT, so file reads keep the bounce buffer
  `fs.cpp` already has.
- **Page size**: the Fold has 4 KB pages. 16 KB-page phones need tracking in 16 KB units; later.

### Risks

1. A missed `tpidr_el0` write or x18 use corrupts the host thread. The loader scans every word of every module
   and refuses to start on an instruction it does not know.
2. Executable memory: the modules are written to anonymous memory and then made executable. Android allows this
   for apps (it is how its own runtimes work); to be confirmed on the phone in step 1.
3. Host code that shares data with game threads has only ever run on x64 (strong memory ordering). The NVN decode
   ring and the kernel's lock-free paths need a review for arm64.

Fallback if direct execution fails on the phone: compile the recompiled C++ for arm64 on the PC. That brings the
distribution question back (see section 3).

## 2. Renderer: Vulkan

The game's NVN calls are already recorded and replayed into a plain `DrawState`, and the renderer sits behind a
37-line interface (`src/gpu/renderer.h`). Everything above that line is free of Direct3D.

| | New Vulkan backend | D3D11 renderer on DXVK (native build) |
|---|---|---|
| Code to write | about 11,000 lines mirrored from `src/gpu/d3d11` | WSI glue, built-in shaders as blobs, Win32 parts of the renderer |
| Shaders | SPIR-V output for the direct compiler (`src/gpu/dxbc/hlsl.cpp`) | direct DXBC: 3,751 of 3,764 VS/PS build today |
| Known problem | none yet | DXVK's new DXBC front end aborts on our compute shaders (Proton 11, open) |
| Memory | ours to control | 7.1 to 10.5 GB for the process on the Steam Deck; the phone has 12 GB in all |
| Driver | Vulkan 1.1 plus what we choose to use | Vulkan 1.3 and a long feature list, on Qualcomm's driver (Turnip for the 830 lost the device in SvR 2011's tests) |
| Android support | SDL3 gives the surface | not known to exist; would need DXVK's source and build system |
| Also helps | Steam Deck and Linux without Proton's DXVK | nothing else |

Choice: the Vulkan backend. The memory figures and the open DXVK abort are the evidence against the other route,
and it would depend on a build nobody has made for Android.

- **Shaders.** The translator writes HLSL text; `hlsl.cpp` already parses that dialect and emits DXBC without
  Microsoft's compiler. A second code generator there emits SPIR-V, so no compiler ships in the APK. Stages:
  vertex, pixel, compute (the game's geometry shader is already emulated on the CPU).
- **Layout.** `src/gpu/vulkan/`: renderer, texture cache, pipeline cache, mirroring the D3D11 files so fixes on
  `master` can be carried over. Pipelines need blend and target formats in their key, which the D3D11 key lacks.
- **Compute.** The game's physics and culling run as compute kernels on windows of guest memory (8 raw buffers).
  This is needed for gameplay, not for the title screen.
- **Textures.** BC1-BC7 are uploaded as they are; the Adreno 830's support is checked in step 1 (else decoded on
  the CPU). ASTC decoding is a stub today.
- **Left out on Android at first:** FSR 3, DLSS, SSAA, frame capture. FSR 1 and FXAA are small.
- `src/gpu/formats.h` uses DXGI names: a small enum of our own replaces the Windows header.

## 3. Install: on the phone, nothing shipped

SvR 2011's APK holds its recompiled game code and its converted shaders; only the game data comes from the
player's disc image. This repository never distributes anything derived from the game, and with direct execution
it does not need to: **the APK holds the runtime and the launcher only.**

- The launcher's Install page takes the player's base game, the 4.0.1 update and DLC (`.nsp` / `.xci`) and
  `prod.keys` through the system file picker, and runs the existing installer (`src/loader`). It needs three
  small ports: file reads from a descriptor, AES-128-ECB, SHA-256.
- The game folder goes to shared storage (`games/MUA3 Native`), as SvR 2011 does, so saves survive an uninstall
  and can be reached over USB. That needs the "all files" permission; app-private storage is the alternative.
- Keys are read at install time and not kept.
- Shaders are built on the phone from the installed game, as on the PC.
- For tests before the Install page exists: the PC's installed `game` folder is pushed with adb.

Decisions that are the owner's, none needed to start:

- Shared storage with the "all files" permission, or app-private storage.
- Whether a release APK is published, and when.
- Problem reports: SvR 2011's flow can be reused (Kaiko's Ports, id `mua3`); live sends need the owner's OK.

## 4. The app

Copied in idea from SvR 2011 (`port\android`, `port\tools\build_apk.py`), written new here:

- **Build:** `scripts/build_apk.py`, no Gradle: NDK r30 + CMake + Ninja, aapt2, javac, d8, zipalign (16 KB),
  apksigner. All tools are already in `D:\Android`. Min SDK 29, target 36. The signing key is made once, kept
  outside the repository, and the build fails if it is missing (a new key cannot update an installed app).
- **Activities:** Install (storage access, first run), Launcher (Play, Settings, Install / repair, Updates,
  Report a problem), Game (SDL's activity).
- **Fold:** the game activity handles every configuration change itself and never restarts; the renderer drops
  and re-creates its surface when SDL's window changes, with delayed re-checks; a 60 Hz mode is requested again
  on focus (the cover and inner screens have their own modes).
- **Touch:** drawn by the game (ImGui), sized from the 16:9 area so the inner screen does not make them huge,
  hidden while a controller is connected, all released on focus loss. Phone parts that Android lists as gamepads
  are ignored.
- **Audio / input:** the SDL back ends that already exist. **Movies:** black at first, then Android's decoder.
- **Logs:** GPU report, memory, thermal state and Android's last exit reasons, from the first build.

## 5. Steps

Each step is tested on the phone and committed.

| # | Step | Done when |
|---|---|---|
| 0 | Runtime builds for arm64 (CMake Android branch, Windows calls behind `#if`) | `libmain.so` links |
| 1 | APK that starts, logs the phone's facts (address space, page size, GPU report), loads the modules and runs `rtld` | the game's first log lines appear |
| 2 | Kernel and services on Android: threads, waits, files, memory | the game reaches its first NVN calls |
| 3 | Vulkan: surface, targets, textures, vertex and pixel shaders | first picture, then the title screen |
| 4 | Compute, the rest of the draw state | a level plays |
| 5 | Sound, controller, saves | a level with sound, saved and loaded |
| 6 | Touch controls, fold / unfold, pause and resume | both screens, folding mid-game |
| 7 | Launcher and Install page | install from a dump on the phone |
| 8 | Speed and memory: 60 fps target, pacing, thermal | steady frame rate through a level |
| 9 | Movies, updates, report page, LAN play | |

## 6. Rules for this work

- Own branch and worktree; changes to shared files stay small (`#if` blocks, new files beside the old ones).
- The Windows build must keep building from the same tree.
- Builds on CPUs 8-15, below normal priority, 4 jobs, under `build\locks\build`.
- On the phone: only this app and its own files.
- Nothing is published, and no report is sent, without the owner's OK.

## Scan results

Every instruction word in the code sections of the five modules (9.2 million words), 2026-12-23:

| Module | `svc` | `mrs tpidrro_el0` | `mrs cntpct_el0` | `tpidr_el0` read / write | Words naming x18 (rough) |
|---|---|---|---|---|---|
| rtld | 4 | 0 | 0 | 0 | 12 |
| main | 0 | 0 | 0 | 0 | 7,486 |
| subsdk0 | 0 | 0 | 0 | 0 | 7,476 |
| subsdk1 | 0 | 0 | 0 | 0 | 2,503 |
| sdk | 60 | 54 | 32 | 2 / 4 | 7,943 |

- **160 instructions to patch in all**, every one in `sdk` or `rtld`. The game's own module needs none.
- `sdk` has one `svc` per system call (60 different numbers), so each call has a single wrapper to patch.
- No `cntfrq_el0` or `cntvct_el0` read anywhere.
- Other system instructions in `sdk`: FPCR / FPSR / NZCV access, `ctr_el0`, and five cache-maintenance
  instructions. All of these run as they are in an Android process.
- Exclusive loads and stores (5,605) run natively: the exclusive monitor is not needed.
- x18 is in ordinary use in every module, which confirms the x18 swap in the stubs.

## Status, 2026-12-23 (evening)

Done and seen on the Fold 7: direct execution boots the game, the Vulkan renderer shows the title screen and menus at
60 frames a second, touch and controller input work, a save is written, the first level loads (sky, heroes, HUD; level
geometry was still missing in that build).

Built and checked on the PC only, waiting for the phone: the on-screen controls' own look
(`scripts\android\touch_preview.ps1` draws them), sound through SDL, the culling pass that supplies level geometry, a
pause while the app is off the screen.

Shader generator: `scripts\android\corpus_check.ps1` runs it over every shader of the installed game. All 3745
vertex/pixel programs and the 30 known compute kernels compile and pass `spirv-val` (49 s for all of them on the PC,
slowest 400 ms). Double precision appears only in bytes decoded past a program's end, so those lines give zero.

Next, with the phone: check controls, sound and level geometry; then compute dispatch (physics, particles, lights),
texel buffers, integer texture variants, a target sampled while bound, texture eviction; then fold/unfold, the launcher,
install from the player's own dump, movies.

## Status, 2026-12-23 (later)

Seen on the Fold 7 since the last note:
- On-screen controls work (buttons, left stick, camera drag); the D-pad sits in the left side bar, clear of the HUD.
- Sound plays (owner confirmed).
- The first level shows its geometry (culling pass), about 45 frames a second until the phone gets hot (thermal status 3:
  about 22).
- Home and back: the game waits and resumes (SDL's life cycle events only reach an event watcher).
- Unfolding: a new swapchain at the inner screen's size. The picture stays centred there (owner's choice).
- The launcher: home screen, Check the game files, Play; the game runs in its own process.

The Vulkan renderer and the SPIR-V generator now belong to the Vulkan chat (branch claude/vulkan-119cc6); this branch
merges it for renderer updates.

Open here: the install from a dump on the phone (built, being tested), settings, report a problem, updates, movies,
menu label text, the heat in levels, the controls' fade with a controller, one unexplained pause menu.

## Status 2026-12-23, afternoon: the launcher driven through its own screens; the Vulkan chat's first stage on the phone

- **Install, all through the UI** (cover screen, taps only): prod.keys and three dumps picked in Android's file
  chooser, Install, Check, Remove (saves kept), install from nothing, Cancel, install again. All work. The dumps are
  read in place through the chooser's descriptors.
- **Fixed on the way:** an install that was stopped or failed left Play available on a half-written game. An install
  now leaves a marker (`game/.installing`) until it completes.
- **Test aid:** `--es pick_folder <folder>` opens the chooser in that folder of the shared storage.
- **Vulkan stage 6ee483b merged** (f261928): builds unchanged; heroes in colour and lighting right in ST010.
  First entry into the level is a black screen for about 2.5 minutes while the Adreno driver builds the large compute
  pipelines; with the pipeline cache from that run the second start is quick. One kernel (dc62beb5216b5e30) fails
  every run and one hero hangs upside down. 31-36 fps cool, 22-24 fps at thermal status 3. Reported to the Vulkan chat.
- **Open:** the launcher's settings and report pages, a long first install with the screen off, movies, heat.
