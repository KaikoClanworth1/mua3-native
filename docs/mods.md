# Mods

The native port loads MUA3 mods made for the Switch version: mods that replace or add game files (LayeredFS /
"romfs" mods: retextures, edited data tables, UI and audio files). Drop a mod's folder into `mods\` and start the game.

## Installing a mod

The easiest way: drop the mod's download (`.zip`, `.7z`, `.rar`, or its folder) on the launcher's **MODS** page, or
press **ADD MOD OR DLC**. The launcher unpacks it into `mods\` under the name of the mod's own folder (a download
`nova_10_9a80f.zip` holding `Nova\` and a `README.txt` becomes `mods\Nova`, with the README inside), so installing a
newer version of the same mod replaces the old one (the old copy goes to the Recycle Bin). Restart the game if it
is running.

By hand:

1. Open the `mods` folder next to `mua3.exe` (the game makes it on first start).
2. Put the mod's folder in it, one folder per mod. The folder name is the mod's name. Any of these layouts works
   unchanged, so a mod made for an emulator or a modded Switch can be dropped in as it comes:

   | Layout inside `mods\<Mod name>\` | Where it comes from |
   | --- | --- |
   | `romfs\...` | Yuzu / Ryujinx / Sudachi per-mod folders (`load\010060700AC50000\<Mod name>\romfs`) |
   | `010060700AC50000\romfs\...` | most mod downloads |
   | `atmosphere\contents\010060700AC50000\romfs\...` | a modded Switch's SD card |
   | `contents\010060700AC50000\romfs\...` | |
   | `atmosphere\exefs_patches\<any name>\<build id>.ips` | a modded Switch's code patches, next to the above |
   | `DATA\`, `UI\`, `ACTION\`, ... directly | the game's own folders |

   A mod zip that extracts into one extra folder level is found too. A whole emulator folder works as well:
   `mods\010060700AC50000\<Mod A>\romfs`, `mods\010060700AC50000\<Mod B>\romfs`, ... become mods A, B, ...
3. Start the game. Mods are read once at start: after adding, removing or reordering mods, restart the game.

`mods\mods.log` lists every mod after each start: what it replaces, what it adds, conflicts, and anything it
contains that cannot work in this port. The same lines are in `mua3.log` (`[mods]`).

## Load order and turning mods off: `mods\order.txt`

```
# MUA3 mods, in load order: mods lower in the list win when two change the same file.
# A '-' in front of a name turns that mod off. New mod folders are added at the bottom.
Red Hulk
-Gamora Movie Recolor
Elektra 2005
```

- One mod per line, by folder name. When two mods change the same file, the one lower in the list wins (the log
  says `conflict: <file> from 'A' is replaced by 'B'`).
- `-` in front of a name turns that mod off; delete the `-` to turn it on again.
- New folders are added at the bottom, on. Lines for folders that are gone are removed.
- All mods off at once: `[mods] enabled=0` in `mua3.ini` (or the environment variable `MUA3_MODS=0`, for testing
  whether a problem comes from a mod).

## What mods can change

Any file of the game's RomFS. Files keep the exact path and name the game uses. Mods can also add files the game
does not have. The common ones:

| Files | What they hold |
| --- | --- |
| `ACTION\TEXTURE\*.g1t.ZL_` | character textures (retextures) |
| `ACTION\MODEL\*_mdl.bin.ZL_` | character models |
| `DATA\*.bin`, `ACTION\*.bin.ZL_` | data tables (characters, skills, items, ...) |
| `UI\screenlayout\...\*.kslt` | menu and HUD layouts and their textures |
| `UI\string\mes_*_<lang>.bin` | text |
| `SOUND\...` (`.ktsl2asbin`, ...) | sound and music |
| `MOVIE\*.mp4` | videos |

`.ZL_` files are zlib-compressed. The game reads the name it knows: a retexture saved as `X.g1t` where the game has
`X.g1t.ZL_` is never read. The log warns about such a pair (`the game reads X.g1t.ZL_: compressed`).

Added files and folders are part of the RomFS the game sees, so a mod that finds its files by listing a folder (the
game's own directory listing of `rom:/SLOTS`, say, for character-slot mods) lists them along with the game's files.

## Code patches (exefs `.ips`)

Mods that change the game's code ship an IPS patch of the game's main program: `exefs\<build id>.ips` next to their
`romfs\` folder (`E853C44FDF18B88F435925BA22EAD115.ips` for this game's version, 4.0.1). They work here too, as they
come, and turn on and off with `order.txt` like any mod.

- **The first start with a new set of code patches takes longer** (measured on the developer's PC: 84 s for three
  patches together, 34 functions; 44 s for one camera patch, 8 functions; 103 s for Slot Expansion, Nova,
  Third-Person Camera and No ISO Lock together, 189 functions; the next starts with the same set add nothing). The
  port runs the game
  as native PC code built ahead of time, so the functions a patch changes are built again: the setup's recompiler
  reads the patched code and the C++ tools the setup used compile those functions (and only those) into a small
  "patch module", `mods\.exefs\<number>\module.dll`. Nothing is emulated. The game's own copy of each changed
  function is turned off (it no longer matches the code) and the module's version runs instead.
- **While a module is built a small window says so** ("Preparing your mods", with the time so far); the game opens by
  itself afterwards. Starting the game again meanwhile starts no second build: it says that the first start is still at
  it, and closes. Closing the window asks first, then stops the start and the compiler; the next start builds again.
- **Each set of enabled code patches has its own module.** Turning a mod off means its patch is not written: the game's
  own functions match again and run as before, with no build. Turning it back on loads the module built before. A new
  or changed `.ips` gets a new module at the next start. The `.exefs` folder can be deleted at any time; modules are
  built again when needed. An update of the port with a changed recompiler builds each set once more.
- **What it needs**: the setup's `sdk` folder (the setup notes where it is in `setup.ini`) and the C++ tools it
  installed (the same search as the setup's, `src/common/cpp_tools.cpp`: also a Visual Studio that waits for a restart).
  The setup keeps the part of `sdk` this needs in the install folder (`mod_sdk`), so the downloaded package can be
  deleted. If the code can't be built, the whole mod is left out for that launch (its other files alone would break the
  game: a close camera that no longer turns, issue 59), and `mods.log` and the MODS page say so. A message before the
  game starts also names these mods, the reason (the C++ tools are missing, or the build failed) and what to do. It comes
  once per set of mods, not at every start.
- **When Slot Expansion is left out, the mods made for it are too**: new characters and changed abilities (a `SLOTS`
  folder), and a mod that brings its hero select screen (without the code HERO SELECT does not open). All other mods
  still load. With Slot Expansion off or not installed, a mod that brings its hero select screen is left out as well, and
  the message says so. It is told by what the files hold (Slot Expansion's page buttons, its character pictures, a hero
  table longer than 52), not by its name: a mod that changes the game's own screen stays.
- **The patch must be for this version** (the file name is the game's build id). A patch for another version is
  skipped with a line in the log. Patches over the port's own code changes (the frame-rate patch) are refused.
- **`mods.log`** lists, per patch, the records written (code or data), the game functions they change, the module
  used, and conflicts when two mods patch the same bytes with different values (the one lower in `order.txt` wins).
  Two mods writing the same bytes with the same values are no conflict: when one mod's whole patch is inside
  another's (No ISO Lock is built into Slot Expansion), the log says the smaller one changes nothing more and can be
  turned off. `mua3.log` also says
  how many patched functions are in use and whether any part of the patched code has no recompiled version (the game
  stops there with a log line, as for any code the port has no native version of).
- **Two mods with code in the same free place.** Mods keep code of their own in the unused space between the game's
  functions. When two of them put different code in the same place, one would run into the other's code and crash the
  game, in any load order. The port moves the code of one of them to space nobody uses and points its jumps there
  (`src/core/ips_move.h`), so both work; `mods.log` says how many pieces moved. That is only done when every way to the
  moved code is known: a mod that also uses the place as data, points to it from its data, runs on past the end of it, or
  changes the same game instruction as the other mod to the same jump is left out instead (never Slot Expansion, which
  the new characters need, nor a mod with a code module; otherwise the one higher in `order.txt`), and `mods.log` and the
  MODS page say "it can't be used together with ...". Mods made with the same tool write the same code there and need
  nothing moved.
- The port's own changes to a function a patch also changes (camera speed and mouse look on the camera update, for a
  camera mod) wrap the patched version, so both work.
- A mod can bring **code modules** of its own (`exefs\subsdk5`, `subsdk8`, ...) next to its `.ips` file. They are
  recompiled in the same step as the patch and loaded behind the game's own modules. This needs the setup files of the
  same version as the game: with older ones the mod is not loaded, and the MODS page says to update.
  - Without its `.ips` file nothing calls a module, so it is not loaded. An `.ips` file that needs a module the
    download lacks loses that part (`mods.log` says so), and the rest of the patch works.
  - Two mods with the same module load it once. With two versions of one module, the mod lower in the list brings the
    one that is used if it can stand in for the other. If not, the upper mod is not loaded and the MODS page says "it
    can't be used together with ...".
  - Not yet available on Android.
  - Checked in play: a mod that swaps abilities with the D-pad while the ability palette is open, and a loose files
    reader, alone and above Slot Expansion in the list. The ability swap only picks from a hero's **unlocked** abilities,
    and the game gives every hero four, so it needs a mod that adds more.
  - What the loose files reader looks for (seen in play): a folder with the full name of a texture file, extension
    included, holding numbered textures (`STAGE\ST010\ST010_02.g1t.ZL_\0.dds`, `1.dds`, ...), and voice lines as
    `SOUND\Stream_Voice\<number>.ktss`. It also checks for folders with the names of sound banks and for `SLOTS\`; those
    were not tried.
- Text patches (`.pchtxt`), other files in `exefs\` (replacing the program itself) and cheats are not supported.

## New characters (Slot Expansion)

TheChrisYouKnow's **Slot Expansion** adds up to 20 new character slots (a second page on the hero select screen,
ZL / ZR). New characters such as **Nova** are separate mods that each bring a `romfs\SLOTS\<name or number>\` folder; they
only show up while Slot Expansion is installed and on. The launcher's MODS page and `mods.log` say "needs Slot
Expansion" when a character mod is on without it.

- Install Slot Expansion and the characters like any mod (drop the zips on the MODS page). Their order does not
  matter: they change different files.
- Back up `save\` first. Before removing a character (or Slot Expansion), take the new characters off your teams
  and save, as their READMEs say.

### MUA3 Character Creator

Mods made with TheChrisYouKnow's **MUA3 Character Creator** (a page that makes new characters and changes the game's
heroes) install like any other mod: drop the zip it saves on the MODS page. Both kinds work, the one for emulators and
the one named "(Switch)", and a zip with several characters installs each one as its own mod.

- Use **Slot Expansion 1.2** or newer, and its **MUA3 Native** download. The emulator and Switch downloads bring code
  modules (`exefs\subsdk8`, `subsdk9`) the port does not need for this.
- The `.mua3char` file is the tool's project file, not a mod: open it in the Character Creator and save the mod there.
- The first start after adding a character shows its "joins the alliance" card. If the game announces a hero of its own
  at the same moment, a card can stay on screen: restart the game, it does not come back.

### Voice lines

Changed talking lines of the game's own heroes (`SOUND\Stream_Voice\<number>.ktss`, the "Voice Loader" format) work
without any other mod. `mods.log` says how many were replaced, and why a line can't be used (it must be a one-channel
`KTSS` sound with the number of a line the game has).

## What cannot work

- **Cheats** (`cheats\<build id>.txt`, Atmosphere / emulator cheat codes): not supported.
- **DLC files**: mods for the base game's RomFS only (the DLC's own data is a separate package).
- Mods made for another game version than 4.0.1 (the one this port runs) may misbehave: use mods for the latest
  Switch update.

## Caches

- `romfs_index.bin` (the game's file list) holds the game's own files only. Turning mods on or off does not rebuild it.
- Shaders are cached by their content. A mod that changes shaders gets its shaders compiled the first time they are
  drawn (a short hitch once), then cached; the game's own cached shaders stay valid. Nothing needs clearing.
- Textures are cached in memory only, by what the game loads: a retexture of another size or format is a new texture.
  Textures in ASTC format are not decoded yet (shown grey); retextures in the formats the game uses (BC1 / BC3 /
  BC7, RGBA8) work.
- Saves: data-table mods (roster, items, unlocks) can write save data the unmodded game does not expect. Back up
  `save\` before trying such mods.

## For developers

- `src/core/hle/mods.{h,cpp}`: finding mods, `order.txt`, `mods.log`.
- `src/core/hle/services/fs.cpp` (`VirtualRomfs::ApplyMods`): reads the saved game index back into a tree, lays the
  enabled mods over it (same path, any case: replaced; new path: added, with its folders) and builds the RomFS image
  the game reads.
- `hle::ResolveRomfs(rel)`: the host file the game reads for a RomFS path. Code that reads game files itself (menu
  label textures in `menu_mods.cpp`) uses it, so it works on the same bytes as the game.
- For mod list UIs: `hle::mods::Scan(false)` (all mods in order, with `enabled`, `romfs`, `ips`, `HasFiles()`
  (false: no game files found), `layout`, `unsupported`), `hle::mods::SaveOrder(list)`, `hle::mods::Loaded()` (what
  this launch loaded, with replace / add counts and `patched`, the IPS records written) and
  `hle::mods::ChangedSinceLaunch()` ("restart to apply").
- Code patches: `src/core/hle/mods_exefs.cpp` (finds and checks the `.ips` files, writes their records into guest
  memory when main is loaded, builds or loads the patch module, logs), `src/core/ips.h` (the IPS reader shared with the
  recompiler), `recomp.exe --ips <file>... --module <name>` (analyses the patched program with the full build's lists
  and writes only the functions whose words changed, the new code the patch added, and the functions it jumps back
  into, as one file; calls out of the module go through `Dispatch`, every block is a resume point),
  `src/core/cpu/recomp/recomp_module.h` (the module's exports and the table of runtime helpers mua3.exe hands it;
  `Undefined` is among them, for the game's `udf #0` padding after calls that never return that a patched function can
  hold: it never runs, and if it did the game stops with a log line as in the main build; API version 2),
  `recomp.exe --code-module <base>` (keeps a mod's whole code module in the output; `core/system.cpp` maps the modules
  after sdk, and the game's linker, rtld, connects them by name), and
  `CoreFactory::AddPatchModule` (cpu_dynarmic.cpp: each module function is checked against guest memory, takes over
  its entry and resume points, and the game's own turned-off copy gets a jump to it so direct calls stay direct;
  `MUA3_MODS_HOTPATCH=0` turns that off). `MUA3_SDK` names the sdk folder, `MUA3_MODS_DIR` another mods folder
  (tests).
